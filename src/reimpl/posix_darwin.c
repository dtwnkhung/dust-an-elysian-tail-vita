#include "reimpl/posix_darwin.h"
#include "reimpl/mach_gc_shim.h"
#include "reimpl/logger.h"
#include "reimpl/mem_profiler.h"
#include "objc/foundation_shim.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#ifdef __vita__
#undef FAR
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include "kubridge.h"
#else
#include <pthread.h>
#endif

/* Weak import from dyld_resolver.c */
extern void *dust_dlsym_lookup(const char *name) __attribute__((weak));

/* --------------------------------------------------------------------------
 * Data/Save roots & voice.pak VFS ("DUSTVPK1")
 * -------------------------------------------------------------------------- */
static char g_data_root[256] = "ux0:data/dust";
static char g_save_root[256] = "ux0:data/dust/save";

typedef struct {
    uint32_t name_off;
    uint32_t name_len;
    uint32_t data_off;
    uint32_t data_size;
} vpk_entry_t;

static FILE        *g_vpk_fp = NULL;
static uint32_t     g_vpk_phys_pos = 0xFFFFFFFFu;
static uint32_t     g_vpk_count = 0;
static vpk_entry_t *g_vpk_entries = NULL;
static char        *g_vpk_strings = NULL;
static uint32_t     g_vpk_str_base = 0;

/* Keep virtual VFS fds strictly below Darwin RLIMIT_NOFILE (1024) so Mono's
 * wapi fd table accepts them (fds >= 1024 trigger IOException: Too many open files). */
#define DUST_VFS_FD_BASE 512
#define DUST_VFS_MAX_FDS 32
#define DUST_ADPCM_RAW_BUF_SZ 65536u

typedef struct {
    int      raw_fd;         /* >= 0 for disk XNB, -1 for voice.pak slice */
    uint32_t vpk_off;        /* voice.pak offset when raw_fd < 0 */
    uint32_t raw_data_off;   /* byte offset of ADPCM blocks in raw file */
    uint32_t prefix_len;     /* patched XNB header + fmt + dataSize len */
    uint32_t pcm_data_sz;    /* decoded 16-bit PCM byte length */
    uint32_t trailer_len;    /* trailing bytes after ADPCM data (typically 12) */
    uint32_t num_blocks;
    uint16_t channels;
    uint16_t block_align;
    uint16_t samples_per_block;
    uint16_t pcm_blk_bytes;
    int16_t  coef1[7];
    int16_t  coef2[7];
    uint32_t raw_buf_first_blk;
    uint32_t raw_buf_num_blks;
    uint32_t raw_buf_cap_blks;
    uint32_t dec_blk_idx;
    uint8_t  prefix[256];
    uint8_t  trailer[32];
    int16_t  dec_blk[1024];
    uint8_t  raw_buf[DUST_ADPCM_RAW_BUF_SZ];
} adpcm_stream_t;

typedef struct {
    int             in_use;
    uint32_t        data_off;
    uint32_t        data_size;
    uint32_t        cursor;
    adpcm_stream_t *adpcm;
} vfs_fd_t;

static vfs_fd_t g_vfs_fds[DUST_VFS_MAX_FDS];

#ifdef __vita__
static SceKernelLwMutexWork g_vfs_mtx;
static int g_vfs_mtx_init = 0;
static void vfs_lock(void)   { if (g_vfs_mtx_init) sceKernelLockLwMutex(&g_vfs_mtx, 1, NULL); }
static void vfs_unlock(void) { if (g_vfs_mtx_init) sceKernelUnlockLwMutex(&g_vfs_mtx, 1); }
#else
static pthread_mutex_t g_vfs_mtx = PTHREAD_MUTEX_INITIALIZER;
static void vfs_lock(void)   { pthread_mutex_lock(&g_vfs_mtx); }
static void vfs_unlock(void) { pthread_mutex_unlock(&g_vfs_mtx); }
#endif

static void vpk_open(const char *data_root) {
    char pak_path[384];
    snprintf(pak_path, sizeof(pak_path), "%s/voice.pak", data_root);
    FILE *fp = fopen(pak_path, "rb");
    if (!fp) {
        DUST_LOGW("voice.pak not found at %s (VFS disabled)", pak_path);
        return;
    }
    uint8_t hdr[16];
    if (fread(hdr, 1, 16, fp) != 16 || memcmp(hdr, "DUSTVPK1", 8) != 0) {
        DUST_LOGE("voice.pak invalid header");
        fclose(fp);
        return;
    }
    uint32_t version = 0, count = 0;
    memcpy(&version, hdr + 8, 4);
    memcpy(&count, hdr + 12, 4);
    if (version != 1 || count == 0 || count > 100000) {
        DUST_LOGE("voice.pak unsupported version=%u count=%u", version, count);
        fclose(fp);
        return;
    }
    vpk_entry_t *entries = (vpk_entry_t *)malloc(count * sizeof(vpk_entry_t));
    if (!entries || fread(entries, sizeof(vpk_entry_t), count, fp) != count) {
        free(entries);
        fclose(fp);
        return;
    }
    uint32_t str_base = 16u + count * 16u;
    uint32_t str_end = entries[count - 1].name_off + entries[count - 1].name_len + 1u;
    uint32_t str_size = (str_end > str_base) ? (str_end - str_base) : 0;
    char *strings = (char *)malloc(str_size + 1);
    if (!strings || fread(strings, 1, str_size, fp) != str_size) {
        free(entries);
        free(strings);
        fclose(fp);
        return;
    }
    strings[str_size] = '\0';

    setvbuf(fp, NULL, _IOFBF, 65536);
    g_vpk_fp = fp;
    g_vpk_phys_pos = 0xFFFFFFFFu;
    g_vpk_count = count;
    g_vpk_entries = entries;
    g_vpk_strings = strings;
    g_vpk_str_base = str_base;
    DUST_LOGI("voice.pak mounted: %u entries", count);
}

static int strcasecmp_ascii(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static const vpk_entry_t *vpk_find(const char *path) {
    if (!g_vpk_fp || !path) return NULL;
    /* Find "voice/" substring case-insensitively */
    const char *p = path;
    const char *sub = NULL;
    for (; *p; p++) {
        if (tolower((unsigned char)p[0]) == 'v' &&
            tolower((unsigned char)p[1]) == 'o' &&
            tolower((unsigned char)p[2]) == 'i' &&
            tolower((unsigned char)p[3]) == 'c' &&
            tolower((unsigned char)p[4]) == 'e' &&
            (p[5] == '/' || p[5] == '\\')) {
            sub = p;
            break;
        }
    }
    if (!sub) return NULL;

    char norm[256];
    size_t i = 0;
    for (; sub[i] && i < sizeof(norm) - 1; i++) {
        norm[i] = (sub[i] == '\\') ? '/' : (char)tolower((unsigned char)sub[i]);
    }
    norm[i] = '\0';

    /* Binary search on sorted lowercase entries */
    int lo = 0, hi = (int)g_vpk_count - 1;
    while (lo <= hi) {
        int mid = lo + ((hi - lo) >> 1);
        const char *name = g_vpk_strings + (g_vpk_entries[mid].name_off - g_vpk_str_base);
        int cmp = strcasecmp_ascii(norm, name);
        if (cmp == 0) return &g_vpk_entries[mid];
        if (cmp < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * Streaming Native C MS-ADPCM -> 16-bit PCM XNB Decoder
 *
 * MonoGame's C# MSADPCMToPCM.MSADPCM_TO_PCM decodes byte-by-byte via
 * BinaryReader + MemoryStream.ToArray() (stalling 3.8-9.3 SECONDS and
 * allocating 23-52 MB GC per music track on Vita's 444 MHz Cortex-A9).
 *
 * Intercepting uncompressed SoundEffectReader XNBs (wFormatTag == 2) in VFS
 * and streaming decoded 16-bit PCM (wFormatTag = 1) directly into FileStream
 * buffers cuts decode time by ~30x with only 64 KB transient RAM and zero
 * disk asset modifications (covers all 21 music, 13 weather, 1675 voice XNBs).
 * -------------------------------------------------------------------------- */
static int xnb_read_7bit(const uint8_t *buf, size_t len, size_t *pos, uint32_t *out) {
    uint32_t val = 0, shift = 0;
    while (*pos < len && shift < 35u) {
        uint8_t b = buf[(*pos)++];
        val |= (uint32_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) {
            *out = val;
            return 1;
        }
        shift += 7u;
    }
    return 0;
}

static inline uint16_t rd_u16le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static inline uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void wr_u16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}
static inline void wr_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline int32_t adpcm_clamp16(int32_t v) {
#if defined(__arm__)
    int32_t out;
    __asm__("ssat %0, #16, %1" : "=r"(out) : "r"(v));
    return out;
#else
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return v;
#endif
}

static void adpcm_decode_mono(const uint8_t *blk, uint32_t block_align,
                              const int16_t *coef1, const int16_t *coef2,
                              int16_t *out) {
    static const int32_t kAdapt[16] = {
        230, 230, 230, 230, 307, 409, 512, 614,
        768, 614, 512, 409, 307, 230, 230, 230
    };
    static const int32_t kSnib[16] = {
        0, 1, 2, 3, 4, 5, 6, 7, -8, -7, -6, -5, -4, -3, -2, -1
    };
    uint8_t pred = blk[0];
    if (pred >= 7u) pred = 0u;
    const int32_t c1 = coef1[pred];
    const int32_t c2 = coef2[pred];
    int32_t delta = (int16_t)rd_u16le(blk + 1);
    int32_t s1    = (int16_t)rd_u16le(blk + 3);
    int32_t s2    = (int16_t)rd_u16le(blk + 5);
    out[0] = (int16_t)s2;
    out[1] = (int16_t)s1;
    int16_t *dst = out + 2;
    const uint8_t *p = blk + 7;
    const uint8_t *end = blk + block_align;
    while (p < end) {
        uint32_t byte = *p++;
        uint32_t nib0 = byte >> 4;
        int32_t p0 = adpcm_clamp16(((s1 * c1 + s2 * c2) >> 8) + kSnib[nib0] * delta);
        s2 = s1; s1 = p0;
        delta = (kAdapt[nib0] * delta) >> 8;
        if (delta < 16) delta = 16;
        *dst++ = (int16_t)p0;

        uint32_t nib1 = byte & 0x0Fu;
        int32_t p1 = adpcm_clamp16(((s1 * c1 + s2 * c2) >> 8) + kSnib[nib1] * delta);
        s2 = s1; s1 = p1;
        delta = (kAdapt[nib1] * delta) >> 8;
        if (delta < 16) delta = 16;
        *dst++ = (int16_t)p1;
    }
}

static void adpcm_decode_stereo(const uint8_t *blk, uint32_t block_align,
                                const int16_t *coef1, const int16_t *coef2,
                                int16_t *out) {
    static const int32_t kAdapt[16] = {
        230, 230, 230, 230, 307, 409, 512, 614,
        768, 614, 512, 409, 307, 230, 230, 230
    };
    static const int32_t kSnib[16] = {
        0, 1, 2, 3, 4, 5, 6, 7, -8, -7, -6, -5, -4, -3, -2, -1
    };
    uint8_t pL = blk[0]; if (pL >= 7u) pL = 0u;
    uint8_t pR = blk[1]; if (pR >= 7u) pR = 0u;
    const int32_t c1L = coef1[pL], c2L = coef2[pL];
    const int32_t c1R = coef1[pR], c2R = coef2[pR];
    int32_t dL  = (int16_t)rd_u16le(blk + 2);
    int32_t dR  = (int16_t)rd_u16le(blk + 4);
    int32_t s1L = (int16_t)rd_u16le(blk + 6);
    int32_t s1R = (int16_t)rd_u16le(blk + 8);
    int32_t s2L = (int16_t)rd_u16le(blk + 10);
    int32_t s2R = (int16_t)rd_u16le(blk + 12);
    out[0] = (int16_t)s2L; out[1] = (int16_t)s2R;
    out[2] = (int16_t)s1L; out[3] = (int16_t)s1R;
    int16_t *dst = out + 4;
    const uint8_t *p = blk + 14;
    const uint8_t *end = blk + block_align;
    while (p < end) {
        uint32_t byte = *p++;
        uint32_t nibL = byte >> 4;
        int32_t oL = adpcm_clamp16(((s1L * c1L + s2L * c2L) >> 8) + kSnib[nibL] * dL);
        s2L = s1L; s1L = oL;
        dL = (kAdapt[nibL] * dL) >> 8;
        if (dL < 16) dL = 16;
        *dst++ = (int16_t)oL;

        uint32_t nibR = byte & 0x0Fu;
        int32_t oR = adpcm_clamp16(((s1R * c1R + s2R * c2R) >> 8) + kSnib[nibR] * dR);
        s2R = s1R; s1R = oR;
        dR = (kAdapt[nibR] * dR) >> 8;
        if (dR < 16) dR = 16;
        *dst++ = (int16_t)oR;
    }
}

/* Parse XNB header buffer (<=256B) + read trailer; returns newly allocated
 * adpcm_stream_t on match, or NULL if not an MS-ADPCM SoundEffect XNB. */
static adpcm_stream_t *adpcm_try_create(int raw_fd, uint32_t vpk_off, uint32_t raw_file_sz,
                                        const uint8_t *hdr, size_t hdr_len) {
    if (hdr_len < 64u || hdr[0] != 'X' || hdr[1] != 'N' || hdr[2] != 'B') return NULL;
    if (hdr[4] != 5u || (hdr[5] & 0xC0u) != 0u) return NULL; /* uncompressed XNB v5 only */
    uint32_t xnb_sz = rd_u32le(hdr + 6);
    if (xnb_sz != raw_file_sz) return NULL;

    size_t pos = 10u;
    uint32_t rcnt = 0;
    if (!xnb_read_7bit(hdr, hdr_len, &pos, &rcnt) || rcnt != 1u) return NULL;
    uint32_t slen = 0;
    if (!xnb_read_7bit(hdr, hdr_len, &pos, &slen) || pos + slen + 4u > hdr_len) return NULL;
    if (slen < 17u || memcmp(hdr + pos + slen - 17u, "SoundEffectReader", 17u) != 0) return NULL;
    pos += slen + 4u; /* skip reader name + reader version */

    uint32_t shared = 0, type_idx = 0;
    if (!xnb_read_7bit(hdr, hdr_len, &pos, &shared) || shared != 0u) return NULL;
    if (!xnb_read_7bit(hdr, hdr_len, &pos, &type_idx) || type_idx != 1u) return NULL;
    if (pos + 4u > hdr_len) return NULL;

    uint32_t fmt_sz = rd_u32le(hdr + pos);
    pos += 4u;
    if (fmt_sz < 50u || pos + fmt_sz + 4u > hdr_len || pos + fmt_sz + 4u > 256u) return NULL;

    const uint8_t *fmt = hdr + pos;
    uint16_t tag = rd_u16le(fmt + 0);
    uint16_t ch  = rd_u16le(fmt + 2);
    uint32_t hz  = rd_u32le(fmt + 4);
    uint16_t blk = rd_u16le(fmt + 12);
    uint16_t bits = rd_u16le(fmt + 14);
    uint16_t spb  = rd_u16le(fmt + 18);
    uint16_t ncoef = rd_u16le(fmt + 20);
    if (tag != 2u || (ch != 1u && ch != 2u) || bits != 4u || blk <= (uint16_t)(7u * ch) || ncoef < 7u) {
        return NULL;
    }
    uint32_t expected_spb = 2u + ((uint32_t)(blk - 7u * ch) * 2u) / ch;
    if (spb != expected_spb || (uint32_t)spb * ch * 2u > sizeof(((adpcm_stream_t *)0)->dec_blk)) {
        return NULL;
    }

    size_t data_sz_off = pos + fmt_sz;
    uint32_t raw_data_sz = rd_u32le(hdr + data_sz_off);
    size_t raw_data_off = data_sz_off + 4u;
    if (raw_data_sz == 0u || (raw_data_sz % blk) != 0u) return NULL;
    if ((uint64_t)raw_data_off + (uint64_t)raw_data_sz > (uint64_t)raw_file_sz) return NULL;
    uint32_t trailer_len = raw_file_sz - (uint32_t)(raw_data_off + raw_data_sz);
    if (trailer_len > 32u) return NULL;

    uint32_t num_blocks = raw_data_sz / blk;
    uint16_t pcm_blk_bytes = (uint16_t)(spb * ch * 2u);
    uint64_t pcm_total = (uint64_t)num_blocks * (uint64_t)pcm_blk_bytes;
    uint64_t virt_total = (uint64_t)raw_data_off + pcm_total + (uint64_t)trailer_len;
    if (virt_total > 0x7FFFFFFFu) return NULL;

    adpcm_stream_t *st = (adpcm_stream_t *)malloc(sizeof(adpcm_stream_t));
    if (!st) return NULL;

    /* Read trailer bytes once */
    if (trailer_len > 0u) {
        uint32_t tr_off = (uint32_t)(raw_data_off + raw_data_sz);
        size_t got = 0;
        if (raw_fd >= 0) {
            if (lseek(raw_fd, (off_t)tr_off, SEEK_SET) != (off_t)-1) {
                ssize_t r = read(raw_fd, st->trailer, trailer_len);
                if (r > 0) got = (size_t)r;
            }
        } else if (g_vpk_fp) {
            uint32_t want_pos = vpk_off + tr_off;
            if (g_vpk_phys_pos != want_pos) {
                fseek(g_vpk_fp, (long)want_pos, SEEK_SET);
                g_vpk_phys_pos = want_pos;
            }
            got = fread(st->trailer, 1, trailer_len, g_vpk_fp);
            g_vpk_phys_pos += (uint32_t)got;
        }
        if (got != trailer_len) {
            free(st);
            return NULL;
        }
    }

    st->raw_fd            = raw_fd;
    st->vpk_off           = vpk_off;
    st->raw_data_off      = (uint32_t)raw_data_off;
    st->prefix_len        = (uint32_t)raw_data_off;
    st->pcm_data_sz       = (uint32_t)pcm_total;
    st->trailer_len       = trailer_len;
    st->num_blocks        = num_blocks;
    st->channels          = ch;
    st->block_align       = blk;
    st->samples_per_block = spb;
    st->pcm_blk_bytes     = pcm_blk_bytes;
    for (int i = 0; i < 7; i++) {
        st->coef1[i] = (int16_t)rd_u16le(fmt + 22u + (size_t)i * 4u);
        st->coef2[i] = (int16_t)rd_u16le(fmt + 24u + (size_t)i * 4u);
    }
    st->raw_buf_first_blk = 0xFFFFFFFFu;
    st->raw_buf_num_blks  = 0u;
    st->raw_buf_cap_blks  = DUST_ADPCM_RAW_BUF_SZ / blk;
    st->dec_blk_idx       = 0xFFFFFFFFu;

    /* Copy & patch XNB prefix: wFormatTag=1 (PCM), 16-bit, updated file_sz & dataSize */
    memcpy(st->prefix, hdr, raw_data_off);
    wr_u32le(st->prefix + 6u, (uint32_t)virt_total);
    uint8_t *pfmt = st->prefix + pos;
    wr_u16le(pfmt + 0u, 1u);                        /* WAVE_FORMAT_PCM */
    wr_u32le(pfmt + 8u, hz * (uint32_t)ch * 2u);    /* nAvgBytesPerSec */
    wr_u16le(pfmt + 12u, (uint16_t)(ch * 2u));      /* nBlockAlign */
    wr_u16le(pfmt + 14u, 16u);                      /* wBitsPerSample */
    wr_u32le(st->prefix + data_sz_off, (uint32_t)pcm_total);

    static uint32_t s_adpcm_log = 0;
    if (s_adpcm_log < 8u) {
        s_adpcm_log++;
        DUST_LOGI("[ADPCM] Streaming native PCM XNB #%u: ch=%u hz=%u blks=%u (%.2fM -> %.2fM)",
                  (unsigned)s_adpcm_log, (unsigned)ch, (unsigned)hz, (unsigned)num_blocks,
                  (double)raw_data_sz / (1024.0 * 1024.0),
                  (double)pcm_total / (1024.0 * 1024.0));
    }

    return st;
}

static const uint8_t *adpcm_fetch_raw_block(adpcm_stream_t *st, uint32_t blk_idx) {
    if (blk_idx >= st->num_blocks) return NULL;
    if (st->raw_buf_first_blk != 0xFFFFFFFFu &&
        blk_idx >= st->raw_buf_first_blk &&
        blk_idx < st->raw_buf_first_blk + st->raw_buf_num_blks) {
        return st->raw_buf + (size_t)(blk_idx - st->raw_buf_first_blk) * st->block_align;
    }
    uint32_t count = st->num_blocks - blk_idx;
    if (count > st->raw_buf_cap_blks) count = st->raw_buf_cap_blks;
    size_t want_bytes = (size_t)count * st->block_align;
    uint32_t file_off = st->raw_data_off + blk_idx * st->block_align;
    size_t got = 0;

    if (st->raw_fd >= 0) {
        if (lseek(st->raw_fd, (off_t)file_off, SEEK_SET) != (off_t)-1) {
            volatile char sp_mark = 0;
            void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
            while (got < want_bytes) {
                ssize_t r = read(st->raw_fd, st->raw_buf + got, want_bytes - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            dust_mach_gc_leave_blocking(tok);
        }
    } else if (g_vpk_fp) {
        vfs_lock();
        uint32_t want_pos = st->vpk_off + file_off;
        if (g_vpk_phys_pos != want_pos) {
            fseek(g_vpk_fp, (long)want_pos, SEEK_SET);
            g_vpk_phys_pos = want_pos;
        }
        got = fread(st->raw_buf, 1, want_bytes, g_vpk_fp);
        g_vpk_phys_pos += (uint32_t)got;
        vfs_unlock();
    }

    uint32_t got_blks = (uint32_t)(got / st->block_align);
    if (got_blks == 0u) return NULL;
    st->raw_buf_first_blk = blk_idx;
    st->raw_buf_num_blks  = got_blks;
    return st->raw_buf;
}

static size_t adpcm_stream_read(adpcm_stream_t *st, uint32_t *cursor_io, void *out_buf, size_t nbyte) {
    uint32_t cur = *cursor_io;
    uint32_t pcm_end = st->prefix_len + st->pcm_data_sz;
    uint32_t total = pcm_end + st->trailer_len;
    if (cur >= total || nbyte == 0u) return 0u;

    uint8_t *dst = (uint8_t *)out_buf;
    size_t rem = nbyte;
    if (rem > (size_t)(total - cur)) rem = (size_t)(total - cur);
    size_t done = 0;

    /* 1. Patched XNB prefix */
    if (cur < st->prefix_len && rem > 0u) {
        size_t take = (size_t)(st->prefix_len - cur);
        if (take > rem) take = rem;
        memcpy(dst, st->prefix + cur, take);
        dst += take; cur += (uint32_t)take; rem -= take; done += take;
    }

    /* 2. Streaming decoded 16-bit PCM region */
    while (cur >= st->prefix_len && cur < pcm_end && rem > 0u) {
        uint32_t pcm_off = cur - st->prefix_len;
        uint32_t blk_idx = pcm_off / st->pcm_blk_bytes;
        uint32_t in_blk  = pcm_off % st->pcm_blk_bytes;

        /* Fast batch loop for full blocks (both aligned direct and odd-dst via dec_blk) */
        if (in_blk == 0u && rem >= st->pcm_blk_bytes) {
            const uint8_t *raw_blk = adpcm_fetch_raw_block(st, blk_idx);
            if (!raw_blk) break;
            uint32_t avail_blks = (st->raw_buf_first_blk + st->raw_buf_num_blks) - blk_idx;
            uint32_t want_blks  = (uint32_t)(rem / st->pcm_blk_bytes);
            if (want_blks > avail_blks) want_blks = avail_blks;
            int dst_aligned = ((((uintptr_t)dst) & 1u) == 0u);
            if (st->channels == 1u) {
                for (uint32_t b = 0; b < want_blks; b++) {
                    if (dst_aligned) {
                        adpcm_decode_mono(raw_blk, st->block_align, st->coef1, st->coef2, (int16_t *)dst);
                    } else {
                        adpcm_decode_mono(raw_blk, st->block_align, st->coef1, st->coef2, st->dec_blk);
                        memcpy(dst, st->dec_blk, st->pcm_blk_bytes);
                    }
                    raw_blk += st->block_align;
                    dst += st->pcm_blk_bytes;
                }
            } else {
                for (uint32_t b = 0; b < want_blks; b++) {
                    if (dst_aligned) {
                        adpcm_decode_stereo(raw_blk, st->block_align, st->coef1, st->coef2, (int16_t *)dst);
                    } else {
                        adpcm_decode_stereo(raw_blk, st->block_align, st->coef1, st->coef2, st->dec_blk);
                        memcpy(dst, st->dec_blk, st->pcm_blk_bytes);
                    }
                    raw_blk += st->block_align;
                    dst += st->pcm_blk_bytes;
                }
            }
            if (!dst_aligned) st->dec_blk_idx = 0xFFFFFFFFu;
            size_t adv = (size_t)want_blks * st->pcm_blk_bytes;
            cur += (uint32_t)adv; rem -= adv; done += adv;
            continue;
        }

        /* Partial or unaligned block via cached dec_blk */
        if (st->dec_blk_idx != blk_idx) {
            const uint8_t *raw_blk = adpcm_fetch_raw_block(st, blk_idx);
            if (!raw_blk) break;
            if (st->channels == 1u) {
                adpcm_decode_mono(raw_blk, st->block_align, st->coef1, st->coef2, st->dec_blk);
            } else {
                adpcm_decode_stereo(raw_blk, st->block_align, st->coef1, st->coef2, st->dec_blk);
            }
            st->dec_blk_idx = blk_idx;
        }
        size_t take = (size_t)(st->pcm_blk_bytes - in_blk);
        if (take > rem) take = rem;
        memcpy(dst, ((const uint8_t *)st->dec_blk) + in_blk, take);
        dst += take; cur += (uint32_t)take; rem -= take; done += take;
    }

    /* 3. XNB SoundEffect trailer (loopStart, loopLength, duration) */
    if (cur >= pcm_end && cur < total && rem > 0u) {
        uint32_t tr_off = cur - pcm_end;
        size_t take = (size_t)(st->trailer_len - tr_off);
        if (take > rem) take = rem;
        memcpy(dst, st->trailer + tr_off, take);
        dst += take; cur += (uint32_t)take; rem -= take; done += take;
    }

    *cursor_io = cur;
    return done;
}

void dust_posix_translate_path(const char *in_path, char *out_path, size_t out_cap) {
    if (!in_path || !out_path || out_cap == 0) return;
    if (strncmp(in_path, "ux0:", 4) == 0 ||
        strncmp(in_path, g_data_root, strlen(g_data_root)) == 0 ||
        strncmp(in_path, g_save_root, strlen(g_save_root)) == 0) {
        snprintf(out_path, out_cap, "%s", in_path);
        return;
    }
    /* Virtual colon-free POSIX roots (/app, /save, /tmp) so MONO_PATH ':' splitting works */
    if (strcmp(in_path, "/app") == 0) {
        snprintf(out_path, out_cap, "%s", g_data_root);
        return;
    }
    if (strncmp(in_path, "/app/", 5) == 0) {
        snprintf(out_path, out_cap, "%s/%s", g_data_root, in_path + 5);
        return;
    }
    if (strcmp(in_path, "/save") == 0) {
        snprintf(out_path, out_cap, "%s", g_save_root);
        return;
    }
    if (strncmp(in_path, "/save/", 6) == 0) {
        snprintf(out_path, out_cap, "%s/%s", g_save_root, in_path + 6);
        return;
    }
    if (strcmp(in_path, "/tmp") == 0) {
        snprintf(out_path, out_cap, "%s/tmp", g_data_root);
        return;
    }
    if (strncmp(in_path, "/tmp/", 5) == 0) {
        snprintf(out_path, out_cap, "%s/tmp/%s", g_data_root, in_path + 5);
        return;
    }
    if (strncmp(in_path, "/var/", 5) == 0 || strncmp(in_path, "/private/", 9) == 0) {
        const char *base = strrchr(in_path, '/');
        snprintf(out_path, out_cap, "%s/%s", g_save_root, base ? base + 1 : in_path);
        return;
    }
    if (in_path[0] == '/') {
        snprintf(out_path, out_cap, "%s%s", g_data_root, in_path);
    } else {
        snprintf(out_path, out_cap, "%s/%s", g_data_root, in_path);
    }
}

static void init_darwin_rune_locale(void);

int dust_posix_init(const char *data_root, const char *save_root) {
    init_darwin_rune_locale();
#ifdef __vita__
    if (!g_vfs_mtx_init) {
        sceKernelCreateLwMutex(&g_vfs_mtx, "dust_vfs", 0, 0, NULL);
        g_vfs_mtx_init = 1;
    }
#endif
    if (data_root && data_root[0]) snprintf(g_data_root, sizeof(g_data_root), "%s", data_root);
    if (save_root && save_root[0]) snprintf(g_save_root, sizeof(g_save_root), "%s", save_root);
    /* Expose colon-free POSIX virtual paths to Foundation/Xamarin/Mono */
    dust_foundation_set_paths("/app", "/save");
#ifdef __vita__
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(g_data_root, 0777);
    sceIoMkdir(g_save_root, 0777);
#else
    mkdir(g_save_root, 0755);
#endif
    vpk_open(g_data_root);
    DUST_LOGI("POSIX/VFS initialized (data='%s', save='%s')", g_data_root, g_save_root);
    return 0;
}

/* --------------------------------------------------------------------------
 * Darwin stat struct translation (32-bit ARMv7 iOS ABI: 4-byte 64-bit align)
 * Packed + aligned(4) matches Apple ARMv7 layout (no 4-byte gap before st_size)
 * and prevents aligned NEON/strd Data Aborts on 4-byte-aligned guest structs.
 * -------------------------------------------------------------------------- */
typedef struct __attribute__((packed, aligned(4))) {
    int32_t  st_dev;
    uint16_t st_mode;
    uint16_t st_nlink;
    uint64_t st_ino;
    uint32_t st_uid;
    uint32_t st_gid;
    int32_t  st_rdev;
    int32_t  st_atime_sec;
    int32_t  st_atime_nsec;
    int32_t  st_mtime_sec;
    int32_t  st_mtime_nsec;
    int32_t  st_ctime_sec;
    int32_t  st_ctime_nsec;
    int32_t  st_birthtime_sec;
    int32_t  st_birthtime_nsec;
    int64_t  st_size;
    int64_t  st_blocks;
    int32_t  st_blksize;
    uint32_t st_flags;
    uint32_t st_gen;
    int32_t  st_lspare;
    int64_t  st_qspare[2];
} dust_darwin_stat_t;

static uint64_t dust_path_ino(const char *path) {
    uint64_t h = 14695981039346656037ULL;
    if (path) {
        for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
            unsigned char c = *p;
            if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
            h ^= (uint64_t)c;
            h *= 1099511628211ULL;
        }
    }
    return (h == 0) ? 1ULL : h;
}

static void fill_darwin_stat_from_native(dust_darwin_stat_t *dst, const struct stat *src, uint64_t fallback_ino) {
    dust_darwin_stat_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.st_dev = (src->st_dev != 0) ? (int32_t)src->st_dev : 1;
    tmp.st_mode = (uint16_t)src->st_mode;
    tmp.st_nlink = (uint16_t)(src->st_nlink ? src->st_nlink : 1);
    tmp.st_ino = (src->st_ino != 0) ? (uint64_t)src->st_ino : fallback_ino;
    tmp.st_uid = (uint32_t)src->st_uid;
    tmp.st_gid = (uint32_t)src->st_gid;
    tmp.st_rdev = (int32_t)src->st_rdev;
    tmp.st_atime_sec = (int32_t)src->st_atime;
    tmp.st_mtime_sec = (int32_t)src->st_mtime;
    tmp.st_ctime_sec = (int32_t)src->st_ctime;
    tmp.st_size = (int64_t)src->st_size;
    tmp.st_blocks = (int64_t)src->st_blocks;
    tmp.st_blksize = (int32_t)(src->st_blksize ? src->st_blksize : 4096);
    memcpy(dst, &tmp, sizeof(tmp));
}

/* --------------------------------------------------------------------------
 * File I/O shims (with voice.pak VFS support)
 * -------------------------------------------------------------------------- */
#define DUST_DEV_URANDOM_FD 496
#define DUST_DEV_NULL_FD    497

static uint64_t g_urandom_state = 0x9E3779B97F4A7C15ULL;

static void fill_urandom(void *buf, size_t nbyte) {
    uint8_t *dst = (uint8_t *)buf;
    vfs_lock();
#ifdef __vita__
    g_urandom_state ^= sceKernelGetProcessTimeWide();
#endif
    if (g_urandom_state == 0) g_urandom_state = 0x2545F4914F6CDD1DULL;
    for (size_t i = 0; i < nbyte; i++) {
        uint64_t x = g_urandom_state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        g_urandom_state = x;
        dst[i] = (uint8_t)((x * 0x2545F4914F6CDD1DULL) >> 56);
    }
    vfs_unlock();
}

static int      g_fd_darwin_oflags[128];
static uint64_t g_fd_darwin_ino[128];

static int shim_open(const char *path, int oflag, ...) {
    if (path) {
        if (strcmp(path, "/dev/urandom") == 0 || strcmp(path, "/dev/random") == 0) {
            return DUST_DEV_URANDOM_FD;
        }
        if (strcmp(path, "/dev/null") == 0) {
            return DUST_DEV_NULL_FD;
        }
    }
    mode_t mode = 0666;
    if (oflag & 0x0200 /* Darwin O_CREAT */) {
        va_list ap;
        va_start(ap, oflag);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }

    uint64_t t0 = dust_prof_now_us();
    const vpk_entry_t *ve = vpk_find(path);
    if (ve) {
        vfs_lock();
        adpcm_stream_t *adpcm = NULL;
        if (g_vpk_fp && ve->data_size >= 64u) {
            uint8_t hdr[256];
            size_t want = (ve->data_size < sizeof(hdr)) ? ve->data_size : sizeof(hdr);
            if (g_vpk_phys_pos != ve->data_off) {
                fseek(g_vpk_fp, (long)ve->data_off, SEEK_SET);
                g_vpk_phys_pos = ve->data_off;
            }
            size_t got = fread(hdr, 1, want, g_vpk_fp);
            g_vpk_phys_pos += (uint32_t)got;
            if (got >= 64u) {
                adpcm = adpcm_try_create(-1, ve->data_off, ve->data_size, hdr, got);
            }
        }
        for (int i = 0; i < DUST_VFS_MAX_FDS; i++) {
            if (!g_vfs_fds[i].in_use) {
                g_vfs_fds[i].in_use = 1;
                g_vfs_fds[i].data_off = ve->data_off;
                g_vfs_fds[i].data_size = adpcm ? (adpcm->prefix_len + adpcm->pcm_data_sz + adpcm->trailer_len)
                                               : ve->data_size;
                g_vfs_fds[i].cursor = 0;
                g_vfs_fds[i].adpcm = adpcm;
                vfs_unlock();
                dust_prof_note_open(path, (uint32_t)(dust_prof_now_us() - t0));
                return DUST_VFS_FD_BASE + i;
            }
        }
        vfs_unlock();
        if (adpcm) free(adpcm);
        errno = EMFILE;
        return -1;
    }

    /* Translate Darwin open flags -> native flags */
    int nf = 0;
    int acc = oflag & 3;
    if (acc == 0) nf |= O_RDONLY;
    else if (acc == 1) nf |= O_WRONLY;
    else nf |= O_RDWR;
    if (oflag & 0x0008) nf |= O_APPEND;
    if (oflag & 0x0200) nf |= O_CREAT;
    if (oflag & 0x0400) nf |= O_TRUNC;
    if (oflag & 0x0800) nf |= O_EXCL;

    char translated[512];
    dust_posix_translate_path(path, translated, sizeof(translated));
    int fd = open(translated, nf, mode);
    uint32_t open_us = (uint32_t)(dust_prof_now_us() - t0);
    if (fd >= 0) {
        dust_prof_note_open(translated, open_us);
    }

    /* Stream-decode uncompressed MS-ADPCM SoundEffect XNBs (music and sfx/weather) */
    if (fd >= 0 && acc == 0) {
        size_t tlen = strlen(translated);
        if (tlen > 4u && strcasecmp_ascii(translated + tlen - 4u, ".xnb") == 0) {
            uint8_t hdr[256];
            ssize_t got = read(fd, hdr, sizeof(hdr));
            if (got >= 64 && hdr[0] == 'X' && hdr[1] == 'N' && hdr[2] == 'B' && (hdr[5] & 0xC0u) == 0u) {
                struct stat st;
                if (fstat(fd, &st) == 0 && st.st_size > 64 && st.st_size <= 0x7FFFFFFFLL) {
                    adpcm_stream_t *adpcm = adpcm_try_create(fd, 0u, (uint32_t)st.st_size, hdr, (size_t)got);
                    if (adpcm) {
                        vfs_lock();
                        for (int i = 0; i < DUST_VFS_MAX_FDS; i++) {
                            if (!g_vfs_fds[i].in_use) {
                                g_vfs_fds[i].in_use = 1;
                                g_vfs_fds[i].data_off = 0;
                                g_vfs_fds[i].data_size = adpcm->prefix_len + adpcm->pcm_data_sz + adpcm->trailer_len;
                                g_vfs_fds[i].cursor = 0;
                                g_vfs_fds[i].adpcm = adpcm;
                                vfs_unlock();
                                return DUST_VFS_FD_BASE + i;
                            }
                        }
                        vfs_unlock();
                        free(adpcm);
                    }
                }
            }
            lseek(fd, 0, SEEK_SET);
        }
    }
    if (fd >= 0 && fd < 128) {
        g_fd_darwin_oflags[fd] = oflag & (3 | 0x0008 /* O_APPEND */ | 0x0004 /* O_NONBLOCK */);
        g_fd_darwin_ino[fd] = dust_path_ino(translated);
    }
    if (fd >= 0) {
        const char *m = strstr(translated, "/maps/");
        if (m) {
            m += 6;
            size_t len = strlen(m);
            if (len > 4 && strcmp(m + len - 4, ".map") == 0) {
                extern void dust_mem_set_current_map(const char *map_name);
                dust_mem_set_current_map(m);
            }
        }
    }
    return fd;
}

static ssize_t shim_read(int fd, void *buf, size_t nbyte) {
    dust_mach_gc_poll_safepoint();
    if (fd == DUST_DEV_URANDOM_FD) {
        if (buf && nbyte > 0) fill_urandom(buf, nbyte);
        return (ssize_t)nbyte;
    }
    if (fd == DUST_DEV_NULL_FD) {
        return 0;
    }
    uint64_t t0 = dust_prof_now_us();
    if (fd >= DUST_VFS_FD_BASE && fd < DUST_VFS_FD_BASE + DUST_VFS_MAX_FDS) {
        vfs_fd_t *vf = &g_vfs_fds[fd - DUST_VFS_FD_BASE];
        if (!vf->in_use) { errno = EBADF; return -1; }
        if (vf->adpcm) {
            size_t got = adpcm_stream_read(vf->adpcm, &vf->cursor, buf, nbyte);
            dust_prof_add_io((uint32_t)(dust_prof_now_us() - t0), (uint32_t)got);
            return (ssize_t)got;
        }
        vfs_lock();
        if (!vf->in_use) { vfs_unlock(); errno = EBADF; return -1; }
        uint32_t rem = (vf->cursor < vf->data_size) ? (vf->data_size - vf->cursor) : 0;
        size_t to_read = nbyte < rem ? nbyte : rem;
        if (to_read > 0 && g_vpk_fp) {
            uint32_t want_pos = vf->data_off + vf->cursor;
            if (g_vpk_phys_pos != want_pos) {
                fseek(g_vpk_fp, (long)want_pos, SEEK_SET);
                g_vpk_phys_pos = want_pos;
            }
            to_read = fread(buf, 1, to_read, g_vpk_fp);
            vf->cursor += (uint32_t)to_read;
            g_vpk_phys_pos += (uint32_t)to_read;
        }
        vfs_unlock();
        dust_prof_add_io((uint32_t)(dust_prof_now_us() - t0), (uint32_t)to_read);
        return (ssize_t)to_read;
    }
    ssize_t r;
    if (nbyte >= 4096) {
        volatile char sp_mark = 0;
        void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
        r = read(fd, buf, nbyte);
        dust_mach_gc_leave_blocking(tok);
    } else {
        r = read(fd, buf, nbyte);
    }
    dust_prof_add_io((uint32_t)(dust_prof_now_us() - t0), (r > 0) ? (uint32_t)r : 0u);
    return r;
}

static ssize_t shim_write(int fd, const void *buf, size_t nbyte) {
    if (fd == DUST_DEV_NULL_FD || fd == DUST_DEV_URANDOM_FD) {
        return (ssize_t)nbyte;
    }
    if (fd == 1 || fd == 2) {
        if (buf && nbyte > 0) DUST_LOGI("[STDIO] %.*s", (int)(nbyte < 1024 ? nbyte : 1024), (const char *)buf);
        return (ssize_t)nbyte;
    }
    return write(fd, buf, nbyte);
}

static FILE *g_stderrp;
static FILE *g_stdoutp;

static int shim_vfprintf(FILE *stream, const char *fmt, va_list ap) {
    if (stream == stderr || stream == stdout || stream == g_stderrp || stream == g_stdoutp) {
        char buf[1024];
        int n = vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
        if (n > 0) DUST_LOGI("[STDERR] %s", buf);
        return n;
    }
    return vfprintf(stream, fmt, ap);
}

static int shim_fprintf(FILE *stream, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = shim_vfprintf(stream, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = shim_vfprintf(stdout, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_puts(const char *s) {
    if (s) DUST_LOGI("[STDOUT] %s", s);
    return 0;
}

static int shim_fputs(const char *s, FILE *stream) {
    if (stream == stderr || stream == stdout || stream == g_stderrp || stream == g_stdoutp) {
        if (s) DUST_LOGI("[STDERR] %s", s);
        return 0;
    }
    return fputs(s, stream);
}

static size_t shim_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream) {
    if (stream == stderr || stream == stdout || stream == g_stderrp || stream == g_stdoutp) {
        size_t total = size * nmemb;
        if (ptr && total > 0) {
            DUST_LOGI("[STDERR] %.*s", (int)(total < 1024 ? total : 1024), (const char *)ptr);
        }
        return nmemb;
    }
    return fwrite(ptr, size, nmemb, stream);
}

static int shim_nanosleep(const struct timespec *req, struct timespec *rem) {
    volatile char sp_mark = 0;
    void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
    int rc = nanosleep(req, rem);
    dust_mach_gc_leave_blocking(tok);
    return rc;
}

static void shim_abort(void) {
    DUST_LOGE("FATAL: guest called abort()!");
#ifdef __arm__
    uintptr_t fp = 0;
    __asm__ volatile("mov %0, r7" : "=r"(fp));
    for (int i = 0; i < 16 && fp > 0x10000u && (fp & 3u) == 0; i++) {
        uint32_t *frame = (uint32_t *)fp;
        uint32_t next_fp = frame[0];
        uint32_t lr = frame[1];
        DUST_LOGE("  bt[%d]: fp=0x%08x lr=0x%08x (off=0x%08x)",
                  i, (unsigned)fp, (unsigned)lr,
                  (lr >= 0x8edfc000u) ? (unsigned)(lr - 0x8edfc000u) : 0u);
        if (next_fp <= fp || next_fp - fp > 0x100000u) break;
        fp = next_fp;
    }
#endif
    dust_log_flush();
    abort();
}

static void shim_exit(int status) {
    DUST_LOGE("guest called exit(%d)!", status);
    dust_log_flush();
    exit(status);
}

static void shim__exit(int status) {
    DUST_LOGE("guest called _exit(%d)!", status);
    dust_log_flush();
    _exit(status);
}

static int64_t shim_lseek_common(int fd, int64_t offset, int whence) {
    if (fd == 0 || fd == 1 || fd == 2 || fd == DUST_DEV_URANDOM_FD || fd == DUST_DEV_NULL_FD) {
        errno = ESPIPE;
        return -1;
    }
    if (fd >= DUST_VFS_FD_BASE && fd < DUST_VFS_FD_BASE + DUST_VFS_MAX_FDS) {
        vfs_lock();
        vfs_fd_t *vf = &g_vfs_fds[fd - DUST_VFS_FD_BASE];
        if (!vf->in_use) { vfs_unlock(); errno = EBADF; return -1; }
        int64_t next = 0;
        if (whence == SEEK_SET) next = offset;
        else if (whence == SEEK_CUR) next = (int64_t)vf->cursor + offset;
        else if (whence == SEEK_END) next = (int64_t)vf->data_size + offset;
        if (next < 0) next = 0;
        if (next > (int64_t)vf->data_size) next = (int64_t)vf->data_size;
        vf->cursor = (uint32_t)next;
        vfs_unlock();
        return next;
    }
    if (whence == SEEK_SET && offset < 0) {
        errno = EINVAL;
        return -1;
    }
#ifdef __vita__
    /* Vita newlib lseek() uses 32-bit signed off_t (sceIoLseek32).
     * Positive 64-bit SEEK_SET offsets > INT32_MAX (e.g. MonoGame XACT
     * AudioEngine..ctor seeking to (uint32_t)0xFFFFFFFF for an empty XGS
     * section whose count is 0) would truncate to a negative int32_t (-1)
     * and fail with 0x80010051. POSIX lseek allows seeking past EOF on
     * regular files (subsequent reads return 0); clamp underlying fd to EOF
     * and report the requested 64-bit position. */
    if (whence == SEEK_SET && offset > 0x7FFFFFFFLL) {
        off_t end_pos = lseek(fd, 0, SEEK_END);
        if (end_pos != (off_t)-1) {
            return offset;
        }
        return -1;
    }
#endif
    off_t r = lseek(fd, (off_t)offset, whence);
    if (r == (off_t)-1) {
        static int s_lseek_err = 0;
        if (s_lseek_err < 10) {
            s_lseek_err++;
            DUST_LOGW("[POSIX] lseek(fd=%d, off=0x%x_%08x, whence=%d) failed errno=%d",
                      fd, (unsigned)((uint64_t)offset >> 32), (unsigned)(uint64_t)offset,
                      whence, errno);
        }
        if (errno == 81) errno = EINVAL;
        return -1;
    }
    return (int64_t)r;
}

#ifdef __vita__
/* Apple ARMv7 ABI aligns 64-bit off_t to 4 bytes: r0=fd, r1=off_lo, r2=off_hi, r3=whence.
 * Vita AAPCS would skip r1 and read offset from (r2, r3) and whence from [sp+0]. */
static int64_t shim_lseek(int fd, uint32_t offset_lo, uint32_t offset_hi, int whence) {
    int64_t offset = (int64_t)(((uint64_t)offset_hi << 32) | (uint64_t)offset_lo);
    return shim_lseek_common(fd, offset, whence);
}
#else
static int64_t shim_lseek(int fd, int64_t offset, int whence) {
    return shim_lseek_common(fd, offset, whence);
}
#endif

static int shim_close(int fd) {
    if (fd == DUST_DEV_URANDOM_FD || fd == DUST_DEV_NULL_FD) {
        return 0;
    }
    if (fd >= DUST_VFS_FD_BASE && fd < DUST_VFS_FD_BASE + DUST_VFS_MAX_FDS) {
        vfs_lock();
        vfs_fd_t *vf = &g_vfs_fds[fd - DUST_VFS_FD_BASE];
        adpcm_stream_t *adpcm = vf->adpcm;
        vf->adpcm = NULL;
        vf->in_use = 0;
        vfs_unlock();
        if (adpcm) {
            if (adpcm->raw_fd >= 0) close(adpcm->raw_fd);
            free(adpcm);
        }
        return 0;
    }
    if (fd >= 0 && fd < 128) {
        g_fd_darwin_oflags[fd] = 0;
        g_fd_darwin_ino[fd] = 0;
    }
    return close(fd);
}

static int shim_stat(const char *path, dust_darwin_stat_t *st) {
    if (!path || !st) { errno = EINVAL; return -1; }
    const vpk_entry_t *ve = vpk_find(path);
    if (ve) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_size = (int64_t)ve->data_size;
        st->st_blksize = 4096;
        return 0;
    }
    char translated[512];
    dust_posix_translate_path(path, translated, sizeof(translated));
    struct stat ns;
    if (stat(translated, &ns) != 0) return -1;
    fill_darwin_stat_from_native(st, &ns, dust_path_ino(translated));
    return 0;
}

static int shim_fstat(int fd, dust_darwin_stat_t *st) {
    if (!st) { errno = EINVAL; return -1; }
    if (fd == DUST_DEV_URANDOM_FD || fd == DUST_DEV_NULL_FD) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFCHR | 0666;
        st->st_nlink = 1;
        st->st_blksize = 4096;
        return 0;
    }
    if (fd >= DUST_VFS_FD_BASE && fd < DUST_VFS_FD_BASE + DUST_VFS_MAX_FDS) {
        vfs_lock();
        vfs_fd_t *vf = &g_vfs_fds[fd - DUST_VFS_FD_BASE];
        if (!vf->in_use) { vfs_unlock(); errno = EBADF; return -1; }
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_size = (int64_t)vf->data_size;
        st->st_blksize = 4096;
        vfs_unlock();
        return 0;
    }
    struct stat ns;
    if (fstat(fd, &ns) != 0) return -1;
    uint64_t ino = (fd >= 0 && fd < 128 && g_fd_darwin_ino[fd] != 0)
                       ? g_fd_darwin_ino[fd]
                       : (uint64_t)(0x100000u + (uint32_t)fd);
    fill_darwin_stat_from_native(st, &ns, ino);
    return 0;
}

static FILE *shim_fopen(const char *path, const char *mode) {
    char translated[512];
    dust_posix_translate_path(path, translated, sizeof(translated));
    return fopen(translated, mode);
}

static int shim_access(const char *path, int amode) {
    if (vpk_find(path)) return 0;
    char translated[512];
    dust_posix_translate_path(path, translated, sizeof(translated));
    return access(translated, amode);
}

/* Darwin 64-bit-inode struct dirent (iOS ARMv7): d_name MUST be at offset 21!
 * Vita newlib struct dirent has 88-byte SceIoStat before d_name. */
typedef struct __attribute__((packed, aligned(4))) {
    uint64_t d_ino;
    uint64_t d_seekoff;
    uint16_t d_reclen;
    uint16_t d_namlen;
    uint8_t  d_type;
    char     d_name[1024];
} dust_darwin_dirent_t;

_Static_assert(offsetof(dust_darwin_dirent_t, d_name) == 21,
               "Darwin dirent.d_name must be at offset 21");

typedef struct {
    DIR                 *native_dir;
    dust_darwin_dirent_t darwin_ent;
} dust_dir_t;

static void *shim_opendir(const char *path) {
    if (!path) { errno = EINVAL; return NULL; }
    char translated[512];
    dust_posix_translate_path(path, translated, sizeof(translated));
    DIR *nd = opendir(translated);
    if (!nd) return NULL;
    dust_dir_t *dd = (dust_dir_t *)calloc(1, sizeof(dust_dir_t));
    if (!dd) { closedir(nd); errno = ENOMEM; return NULL; }
    dd->native_dir = nd;
    return dd;
}

static dust_darwin_dirent_t *shim_readdir(void *dirp) {
    dust_dir_t *dd = (dust_dir_t *)dirp;
    if (!dd || !dd->native_dir) { errno = EBADF; return NULL; }
    struct dirent *ne = readdir(dd->native_dir);
    if (!ne) return NULL;
    memset(&dd->darwin_ent, 0, sizeof(dd->darwin_ent));
    dd->darwin_ent.d_ino = 1;
    dd->darwin_ent.d_seekoff = 0;
    size_t nlen = strlen(ne->d_name);
    if (nlen >= sizeof(dd->darwin_ent.d_name)) nlen = sizeof(dd->darwin_ent.d_name) - 1;
    memcpy(dd->darwin_ent.d_name, ne->d_name, nlen);
    dd->darwin_ent.d_name[nlen] = '\0';
    dd->darwin_ent.d_namlen = (uint16_t)nlen;
    dd->darwin_ent.d_reclen = (uint16_t)((21u + nlen + 1u + 3u) & ~3u);
#ifdef __vita__
    dd->darwin_ent.d_type = SCE_S_ISDIR(ne->d_stat.st_mode) ? 4 /* DT_DIR */ : 8 /* DT_REG */;
#elif defined(DT_UNKNOWN)
    dd->darwin_ent.d_type = ne->d_type;
#else
    dd->darwin_ent.d_type = 0;
#endif
    return &dd->darwin_ent;
}

static int shim_closedir(void *dirp) {
    dust_dir_t *dd = (dust_dir_t *)dirp;
    if (!dd) { errno = EBADF; return -1; }
    int rc = dd->native_dir ? closedir(dd->native_dir) : 0;
    free(dd);
    return rc;
}

static int shim_mkdir(const char *path, mode_t mode) {
    char translated[512];
    dust_posix_translate_path(path, translated, sizeof(translated));
    return mkdir(translated, mode);
}

static int shim_unlink(const char *path) {
    char translated[512];
    dust_posix_translate_path(path, translated, sizeof(translated));
    return unlink(translated);
}

static int shim_rmdir(const char *path) {
    char translated[512];
    dust_posix_translate_path(path, translated, sizeof(translated));
    return rmdir(translated);
}

static int shim_chdir(const char *path) { (void)path; return 0; }
static int shim_chmod(const char *path, mode_t m) { (void)path; (void)m; return 0; }
static char *shim_getcwd(char *buf, size_t size) {
    if (!buf || size == 0) return NULL;
    snprintf(buf, size, "%s", g_data_root);
    return buf;
}
static int shim_fsync(int fd) { (void)fd; return 0; }
#ifdef __vita__
static int shim_ftruncate(int fd, uint32_t len_lo, uint32_t len_hi) {
    int64_t len = (int64_t)(((uint64_t)len_hi << 32) | (uint64_t)len_lo);
    return ftruncate(fd, (off_t)len);
}
#else
static int shim_ftruncate(int fd, int64_t len) { return ftruncate(fd, (off_t)len); }
#endif
static int shim_fcntl(int fd, int cmd, ...) {
    int ret = 0;
    if (cmd == 3 /* Darwin F_GETFL */) {
        if (fd >= 0 && fd < 128) {
            ret = g_fd_darwin_oflags[fd];
        } else if (fd >= DUST_VFS_FD_BASE && fd < DUST_VFS_FD_BASE + DUST_VFS_MAX_FDS) {
            ret = 0; /* O_RDONLY */
        }
    } else if (cmd == 4 /* Darwin F_SETFL */) {
        va_list ap;
        va_start(ap, cmd);
        int fl = va_arg(ap, int);
        va_end(ap);
        if (fd >= 0 && fd < 128) {
            g_fd_darwin_oflags[fd] = (g_fd_darwin_oflags[fd] & 3) | (fl & ~3);
        }
    }
    return ret;
}
static int shim_ioctl(int fd, unsigned long req, ...) { (void)fd; (void)req; return -1; }
static ssize_t shim_readlink(const char *p, char *b, size_t s) { (void)p; (void)b; (void)s; errno = EINVAL; return -1; }
static int shim_utime(const char *p, const void *t) { (void)p; (void)t; return 0; }
/* Exact Darwin 64-bit-inode struct statfs (verified against DAET_iOS.armv7:
 * sizeof == 2168 (0x878), f_fstypename @ +0x48, f_mntonname @ +0x58). */
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t f_bsize;          /* +0x00 */
    int32_t  f_iosize;         /* +0x04 */
    uint64_t f_blocks;         /* +0x08 */
    uint64_t f_bfree;          /* +0x10 */
    uint64_t f_bavail;         /* +0x18 */
    uint64_t f_files;          /* +0x20 */
    uint64_t f_ffree;          /* +0x28 */
    int32_t  f_fsid[2];        /* +0x30 */
    uint32_t f_owner;          /* +0x38 */
    uint32_t f_type;           /* +0x3c */
    uint32_t f_flags;          /* +0x40 */
    uint32_t f_fssubtype;      /* +0x44 */
    char     f_fstypename[16]; /* +0x48 */
    char     f_mntonname[1024];/* +0x58 */
    char     f_mntfromname[1024]; /* +0x458 */
    uint32_t f_reserved[8];    /* +0x858 .. +0x878 */
} dust_darwin_statfs_t;

_Static_assert(sizeof(dust_darwin_statfs_t) == 2168,
               "Darwin 64-bit-inode struct statfs must be 2168 bytes");
_Static_assert(offsetof(dust_darwin_statfs_t, f_fstypename) == 0x48,
               "Darwin statfs.f_fstypename must be at offset 0x48");
_Static_assert(offsetof(dust_darwin_statfs_t, f_mntonname) == 0x58,
               "Darwin statfs.f_mntonname must be at offset 0x58");

static void fill_darwin_statfs(dust_darwin_statfs_t *st) {
    memset(st, 0, sizeof(*st));
    st->f_bsize  = 4096;
    st->f_iosize = 4096;
    st->f_blocks = 1048576ULL; /* 4 GB total */
    st->f_bfree  = 524288ULL;  /* 2 GB free */
    st->f_bavail = 524288ULL;  /* 2 GB available */
    st->f_files  = 100000ULL;
    st->f_ffree  = 90000ULL;
    memcpy(st->f_fstypename, "hfs", 4);
    memcpy(st->f_mntonname, "/", 2);
    memcpy(st->f_mntfromname, "ux0:", 5);
}

static int shim_statfs(const char *p, void *b) {
    (void)p;
    if (!b) { errno = EINVAL; return -1; }
    fill_darwin_statfs((dust_darwin_statfs_t *)b);
    return 0;
}

static int shim_statvfs(const char *p, void *b) {
    (void)p;
    if (!b) { errno = EINVAL; return -1; }
    memset(b, 0, 128);
    uint32_t *w = (uint32_t *)b;
    w[0] = 4096u;    /* f_bsize */
    w[1] = 4096u;    /* f_frsize */
    w[2] = 1048576u; /* f_blocks */
    w[3] = 524288u;  /* f_bfree */
    w[4] = 524288u;  /* f_bavail */
    return 0;
}

static int shim_getfsstat(void *b, int bs, int fl) {
    (void)fl;
    if (!b || bs <= 0) return 1;
    if ((size_t)bs < sizeof(dust_darwin_statfs_t)) return 0;
    fill_darwin_statfs((dust_darwin_statfs_t *)b);
    return 1;
}

/* --------------------------------------------------------------------------
 * Darwin system / dyld / blocks / sysctl / iconv / compiler-rt / softfp math
 * -------------------------------------------------------------------------- */
static int shim_NSGetExecutablePath(char *buf, uint32_t *bufsize) {
    /* Return colon-free virtual POSIX path so Mono MONO_PATH splitting never breaks */
    const char *exe = "/app/DAET_iOS.armv7";
    uint32_t need = (uint32_t)strlen(exe) + 1;
    if (!buf || !bufsize || *bufsize < need) {
        if (bufsize) *bufsize = need;
        return -1;
    }
    memcpy(buf, exe, need);
    return 0;
}

static int shim_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    (void)newp; (void)newlen;
    if (!name) { errno = EINVAL; return -1; }
    if (strcmp(name, "hw.cpusubtype") == 0) {
        int32_t v = 9; /* CPU_SUBTYPE_ARM_V7 (verified by @re-assets RE!) */
        if (oldp && oldlenp && *oldlenp >= sizeof(v)) memcpy(oldp, &v, sizeof(v));
        if (oldlenp) *oldlenp = sizeof(v);
        return 0;
    }
    if (strcmp(name, "hw.ncpu") == 0 || strcmp(name, "hw.activecpu") == 0 || strcmp(name, "hw.logicalcpu") == 0) {
        int32_t v = 3;
        if (oldp && oldlenp && *oldlenp >= sizeof(v)) memcpy(oldp, &v, sizeof(v));
        if (oldlenp) *oldlenp = sizeof(v);
        return 0;
    }
    if (strcmp(name, "hw.memsize") == 0) {
        uint64_t v = 512ULL * 1024ULL * 1024ULL;
        if (oldp && oldlenp && *oldlenp >= sizeof(v)) memcpy(oldp, &v, sizeof(v));
        if (oldlenp) *oldlenp = sizeof(v);
        return 0;
    }
    if (strcmp(name, "hw.machine") == 0) {
        const char *m = "iPad2,1";
        size_t len = strlen(m) + 1;
        if (oldp && oldlenp && *oldlenp >= len) memcpy(oldp, m, len);
        if (oldlenp) *oldlenp = len;
        return 0;
    }
    errno = ENOENT;
    return -1;
}

static int shim_sysctl(int *name, unsigned int namelen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    (void)newp; (void)newlen;
    if (name && namelen >= 2 && name[0] == 6 /* CTL_HW */) {
        if (name[1] == 3 /* HW_NCPU */) {
            int32_t v = 3;
            if (oldp && oldlenp && *oldlenp >= sizeof(v)) memcpy(oldp, &v, sizeof(v));
            if (oldlenp) *oldlenp = sizeof(v);
            return 0;
        }
        if (name[1] == 7 /* HW_PAGESIZE */) {
            int32_t v = 4096;
            if (oldp && oldlenp && *oldlenp >= sizeof(v)) memcpy(oldp, &v, sizeof(v));
            if (oldlenp) *oldlenp = sizeof(v);
            return 0;
        }
        if (name[1] == 1 /* HW_MACHINE */) {
            return shim_sysctlbyname("hw.machine", oldp, oldlenp, NULL, 0);
        }
    }
    errno = ENOENT;
    return -1;
}

static void *shim_dlopen(const char *path, int mode) {
    (void)path; (void)mode;
    return (void *)0x1; /* non-NULL handle */
}
static int shim_dlclose(void *handle) { (void)handle; return 0; }
static char *shim_dlerror(void) { return NULL; }
static void *shim_dlsym(void *handle, const char *symbol) {
    (void)handle;
    if (!symbol) return NULL;
    if (dust_dlsym_lookup) {
        void *addr = dust_dlsym_lookup(symbol);
        if (addr) return addr;
    }
    DUST_LOGW("dlsym: unresolved '%s'", symbol);
    return NULL;
}

static void shim_sys_icache_invalidate(void *start, size_t len) {
#ifdef __vita__
    kuKernelFlushCaches(start, len);
#else
    (void)start; (void)len;
#endif
}

static long shim_sysconf(int name) {
    if (name == 29 || name == 30) return 4096; /* _SC_PAGESIZE */
    if (name == 57 || name == 58) return 3;    /* _SC_NPROCESSORS_ONLN */
    return -1;
}
static int shim_getpagesize(void) { return 4096; }
static int shim_getpid(void) { return 1; }
static uint32_t shim_geteuid(void) { return 0; }
static uint32_t shim_getegid(void) { return 0; }
static int shim_gethostname(char *name, size_t len) {
    if (name && len > 0) snprintf(name, len, "psvita");
    return 0;
}
static int shim_getdomainname(char *name, size_t len) {
    if (name && len > 0) snprintf(name, len, "local");
    return 0;
}
static int shim_getloadavg(double loadavg[], int nelem) {
    for (int i = 0; i < nelem; i++) loadavg[i] = 0.1;
    return nelem;
}
static int shim_uname(void *buf) {
    if (buf) memset(buf, 0, 256 * 5);
    return 0;
}

/* Blocks, RuneLocale, Stack Guard, Error, Stdio globals */
/* Real Apple Blocks ABI _Block_copy / _Block_release so stack blocks
 * (e.g. GCController.controllerPausedHandler) survive after caller returns. */
#define DUST_BLOCK_NEEDS_FREE       (1 << 24)
#define DUST_BLOCK_HAS_COPY_DISPOSE (1 << 25)
#define DUST_BLOCK_IS_GLOBAL        (1 << 28)
#define DUST_BLOCK_REFCOUNT_MASK    (0xFFFF)

typedef struct {
    unsigned long reserved;
    unsigned long size;
    void (*copy_helper)(void *dst, const void *src);
    void (*dispose_helper)(const void *src);
} dust_block_desc_t;

typedef struct {
    void              *isa;
    int                flags;
    int                reserved;
    void              *invoke;
    dust_block_desc_t *descriptor;
} dust_block_layout_t;

void *dust_block_copy(const void *arg) {
    if (!arg) return NULL;
    dust_block_layout_t *blk = (dust_block_layout_t *)arg;
    if (blk->flags & DUST_BLOCK_IS_GLOBAL) {
        return blk;
    }
    if (blk->flags & DUST_BLOCK_NEEDS_FREE) {
        __atomic_add_fetch(&blk->flags, 2, __ATOMIC_RELAXED);
        return blk;
    }
    size_t sz = sizeof(dust_block_layout_t);
    if (blk->descriptor && blk->descriptor->size >= sizeof(dust_block_layout_t) &&
        blk->descriptor->size <= 4096u) {
        sz = (size_t)blk->descriptor->size;
    }
    dust_block_layout_t *dst = (dust_block_layout_t *)malloc(sz);
    if (!dst) return NULL;
    memcpy(dst, blk, sz);
    dst->flags = (blk->flags & ~DUST_BLOCK_REFCOUNT_MASK) | DUST_BLOCK_NEEDS_FREE | 2;
    if ((blk->flags & DUST_BLOCK_HAS_COPY_DISPOSE) && blk->descriptor && blk->descriptor->copy_helper) {
        blk->descriptor->copy_helper(dst, blk);
    }
    return dst;
}

void dust_block_release(const void *arg) {
    if (!arg) return;
    dust_block_layout_t *blk = (dust_block_layout_t *)arg;
    if ((blk->flags & DUST_BLOCK_IS_GLOBAL) || !(blk->flags & DUST_BLOCK_NEEDS_FREE)) {
        return;
    }
    int old_rc = blk->flags & DUST_BLOCK_REFCOUNT_MASK;
    if (old_rc > 2) {
        __atomic_sub_fetch(&blk->flags, 2, __ATOMIC_RELAXED);
        return;
    }
    if ((blk->flags & DUST_BLOCK_HAS_COPY_DISPOSE) && blk->descriptor && blk->descriptor->dispose_helper) {
        blk->descriptor->dispose_helper(blk);
    }
    free(blk);
}

static void *shim_Block_copy(const void *blk) { return dust_block_copy(blk); }
static void  shim_Block_release(const void *blk) { dust_block_release(blk); }
static void *g_NSConcreteStackBlock[8];
static void *g_dispatch_main_q[8];

/*
 * Exact 32-bit Darwin ARMv7 _RuneLocale layout (verified against iPhoneOS SDK
 * <runetype.h> and DAET_iOS.armv7 inline ctype loads at offset 0x34):
 *   +0x000: char     __magic[8]
 *   +0x008: char     __encoding[32]
 *   +0x028: uint32_t __sgetrune
 *   +0x02C: uint32_t __sputrune
 *   +0x030: int32_t  __invalid_rune
 *   +0x034: uint32_t __runetype[256]
 *   +0x434: int32_t  __maplower[256]
 *   +0x834: int32_t  __mapupper[256]
 *   +0xC34: _RuneRange x3 + variable/charclasses trailer
 */
typedef struct {
    char     __magic[8];
    char     __encoding[32];
    uint32_t __sgetrune;
    uint32_t __sputrune;
    int32_t  __invalid_rune;
    uint32_t __runetype[256];
    int32_t  __maplower[256];
    int32_t  __mapupper[256];
    uint32_t __trailer[16];
} dust_darwin_rune_locale_t;

_Static_assert(offsetof(dust_darwin_rune_locale_t, __runetype) == 0x34,
               "Darwin 32-bit _DefaultRuneLocale.__runetype must be at offset 0x34");
_Static_assert(offsetof(dust_darwin_rune_locale_t, __maplower) == 0x434,
               "Darwin 32-bit _DefaultRuneLocale.__maplower must be at offset 0x434");
_Static_assert(offsetof(dust_darwin_rune_locale_t, __mapupper) == 0x834,
               "Darwin 32-bit _DefaultRuneLocale.__mapupper must be at offset 0x834");

static dust_darwin_rune_locale_t g_DefaultRuneLocale;
static int g_rune_locale_inited = 0;

static void init_darwin_rune_locale(void) {
    if (g_rune_locale_inited) return;
    g_rune_locale_inited = 1;
    memset(&g_DefaultRuneLocale, 0, sizeof(g_DefaultRuneLocale));
    memcpy(g_DefaultRuneLocale.__magic, "RuneMagA", 8);
    memcpy(g_DefaultRuneLocale.__encoding, "NONE", 4);
    g_DefaultRuneLocale.__invalid_rune = -3; /* _INVALID_RUNE */

    for (int c = 0; c < 256; c++) {
        uint32_t flags = 0;
        if (c < 128) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) flags |= 0x00000100u; /* _CTYPE_A */
            if (c < 0x20 || c == 0x7f)                            flags |= 0x00000200u; /* _CTYPE_C */
            if (c >= '0' && c <= '9')                             flags |= 0x00000400u | (uint32_t)(c - '0'); /* _CTYPE_D */
            if (c >= 0x21 && c <= 0x7e)                           flags |= 0x00000800u; /* _CTYPE_G */
            if (c >= 'a' && c <= 'z')                             flags |= 0x00001000u; /* _CTYPE_L */
            if ((c >= 0x21 && c <= 0x2f) || (c >= 0x3a && c <= 0x40) ||
                (c >= 0x5b && c <= 0x60) || (c >= 0x7b && c <= 0x7e))
                                                                  flags |= 0x00002000u; /* _CTYPE_P */
            if (c == ' ' || (c >= 0x09 && c <= 0x0d))             flags |= 0x00004000u; /* _CTYPE_S */
            if (c >= 'A' && c <= 'Z')                             flags |= 0x00008000u; /* _CTYPE_U */
            if (c >= '0' && c <= '9')                             flags |= 0x00010000u; /* _CTYPE_X */
            else if (c >= 'a' && c <= 'f')                        flags |= 0x00010000u | (uint32_t)(10 + c - 'a');
            else if (c >= 'A' && c <= 'F')                        flags |= 0x00010000u | (uint32_t)(10 + c - 'A');
            if (c == ' ' || c == '\t')                            flags |= 0x00020000u; /* _CTYPE_B */
            if (c >= 0x20 && c <= 0x7e)                           flags |= 0x00040000u | 0x40000000u; /* _CTYPE_R | _CTYPE_SW1 */
            else                                                  flags |= 0x20000000u; /* _CTYPE_SW0 */
        }
        g_DefaultRuneLocale.__runetype[c] = flags;
        g_DefaultRuneLocale.__maplower[c] = (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
        g_DefaultRuneLocale.__mapupper[c] = (c >= 'a' && c <= 'z') ? (c - 'a' + 'A') : c;
    }
}

static uintptr_t g_stack_chk_guard = 0x5A5A5A5Au;
static FILE *g_stderrp = NULL;
static FILE *g_stdoutp = NULL;

static int *shim_error(void) {
#ifdef __vita__
    /* Translate Vita newlib errno codes > 80 to Darwin equivalents (disjoint sets -> idempotent) */
    switch (errno) {
        case 81:  errno = 45; break; /* SCE_ERROR_ERRNO_EUNSUP -> Darwin EOPNOTSUPP */
        case 88:  errno = 78; break; /* newlib ENOSYS          -> Darwin ENOSYS */
        case 90:  errno = 63; break; /* newlib ENAMETOOLONG    -> Darwin ENAMETOOLONG */
        case 91:  errno = 66; break; /* newlib ENOTEMPTY       -> Darwin ENOTEMPTY */
        case 116: errno = 60; break; /* newlib ETIMEDOUT       -> Darwin ETIMEDOUT */
        case 139: errno = 84; break; /* newlib EOVERFLOW       -> Darwin EOVERFLOW */
        default: break;
    }
#endif
    return &errno;
}
static void shim_stack_chk_fail(void) { DUST_LOGE("stack_chk_fail!"); abort(); }
static void shim_assert_rtn(const char *fn, const char *file, int line, const char *expr) {
    DUST_LOGE("ASSERT failed: %s (%s:%d in %s)", expr ? expr : "?", file ? file : "?", line, fn ? fn : "?");
    abort();
}
static unsigned long shim_maskrune(int c, unsigned long f) {
    if (!g_rune_locale_inited) init_darwin_rune_locale();
    if (c < 0 || c >= 256) return 0;
    return (unsigned long)(g_DefaultRuneLocale.__runetype[c] & (uint32_t)f);
}
static int shim_tolower_darwin(int c) {
    if (!g_rune_locale_inited) init_darwin_rune_locale();
    if (c >= 0 && c < 256) return g_DefaultRuneLocale.__maplower[c];
    return c;
}

/* Minimal iconv (UTF-8 / ASCII passthrough) */
static void *shim_iconv_open(const char *tocode, const char *fromcode) {
    (void)tocode; (void)fromcode;
    return (void *)0x1;
}
static int shim_iconv_close(void *cd) { (void)cd; return 0; }
static size_t shim_iconv(void *cd, char **inbuf, size_t *inbytesleft, char **outbuf, size_t *outbytesleft) {
    (void)cd;
    if (!inbuf || !*inbuf || !inbytesleft || !outbuf || !*outbuf || !outbytesleft) return 0;
    size_t n = *inbytesleft < *outbytesleft ? *inbytesleft : *outbytesleft;
    memcpy(*outbuf, *inbuf, n);
    *inbuf += n; *inbytesleft -= n;
    *outbuf += n; *outbytesleft -= n;
    return 0;
}

/* Checked libc variants */
static void *shim_memcpy_chk(void *d, const void *s, size_t n, size_t dl) { (void)dl; return memcpy(d, s, n); }
static void *shim_memset_chk(void *d, int c, size_t n, size_t dl) { (void)dl; return memset(d, c, n); }
static char *shim_strcpy_chk(char *d, const char *s, size_t dl) { (void)dl; return strcpy(d, s); }
static char *shim_strcat_chk(char *d, const char *s, size_t dl) { (void)dl; return strcat(d, s); }
static int shim_snprintf_chk(char *s, size_t n, int fl, size_t sl, const char *fmt, ...) {
    (void)fl; (void)sl;
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(s, n, fmt, ap);
    va_end(ap);
    return r;
}
static int shim_sprintf_chk(char *s, int fl, size_t sl, const char *fmt, ...) {
    (void)fl; (void)sl;
    va_list ap; va_start(ap, fmt);
    int r = vsprintf(s, fmt, ap);
    va_end(ap);
    return r;
}
static int shim_vsnprintf_chk(char *s, size_t n, int fl, size_t sl, const char *fmt, va_list ap) {
    (void)fl; (void)sl;
    return vsnprintf(s, n, fmt, ap);
}
static int shim_vasprintf(char **strp, const char *fmt, va_list ap) {
    if (!strp || !fmt) return -1;
    va_list ap2;
    va_copy(ap2, ap);
    int len = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (len < 0) { *strp = NULL; return -1; }
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) { *strp = NULL; return -1; }
    vsnprintf(buf, (size_t)len + 1, fmt, ap);
    *strp = buf;
    return len;
}
static void shim_memset_pattern16(void *b, const void *pattern16, size_t len) {
    uint8_t *dst = (uint8_t *)b;
    const uint8_t *pat = (const uint8_t *)pattern16;
    while (len >= 16) { memcpy(dst, pat, 16); dst += 16; len -= 16; }
    if (len > 0) memcpy(dst, pat, len);
}

static size_t shim_strlcpy(char *dst, const char *src, size_t size) {
    size_t slen = strlen(src);
    if (size > 0) {
        size_t n = slen < size - 1 ? slen : size - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return slen;
}
static size_t shim_strlcat(char *dst, const char *src, size_t size) {
    size_t dlen = strnlen(dst, size);
    if (dlen == size) return size + strlen(src);
    return dlen + shim_strlcpy(dst + dlen, src, size - dlen);
}

static int shim_asl_log(void *c, void *m, int lvl, const char *fmt, ...) {
    (void)c; (void)m; (void)lvl;
    va_list ap; va_start(ap, fmt);
    dust_log_vprintf("ASL", fmt, ap);
    va_end(ap);
    return 0;
}

static int shim_backtrace(void **arr, int sz) { (void)arr; (void)sz; return 0; }
static char **shim_backtrace_symbols(void *const *arr, int sz) { (void)arr; (void)sz; return NULL; }

/* Softfp compiler-rt & math wrappers */
static int32_t  shim_divsi3(int32_t a, int32_t b) { return b ? a / b : 0; }
static uint32_t shim_udivsi3(uint32_t a, uint32_t b) { return b ? a / b : 0; }
static int32_t  shim_modsi3(int32_t a, int32_t b) { return b ? a % b : 0; }
static uint32_t shim_umodsi3(uint32_t a, uint32_t b) { return b ? a % b : 0; }
static int32_t  shim_divmodsi4(int32_t a, int32_t b, int32_t *rem) {
    int32_t q = b ? a / b : 0;
    if (rem) *rem = b ? a % b : 0;
    return q;
}
static uint32_t shim_udivmodsi4(uint32_t a, uint32_t b, uint32_t *rem) {
    uint32_t q = b ? a / b : 0;
    if (rem) *rem = b ? a % b : 0;
    return q;
}
static int64_t  shim_divdi3(int64_t a, int64_t b) { return b ? a / b : 0; }
static uint64_t shim_udivdi3(uint64_t a, uint64_t b) { return b ? a / b : 0; }
static int64_t  shim_moddi3(int64_t a, int64_t b) { return b ? a % b : 0; }
static uint64_t shim_umoddi3(uint64_t a, uint64_t b) { return b ? a % b : 0; }

static DUST_SOFTFP int64_t  shim_fixdfdi(double a) { return (int64_t)a; }
static DUST_SOFTFP int64_t  shim_fixsfdi(float a) { return (int64_t)a; }
static DUST_SOFTFP uint64_t shim_fixunsdfdi(double a) { return (uint64_t)a; }
static DUST_SOFTFP uint64_t shim_fixunssfdi(float a) { return (uint64_t)a; }
static DUST_SOFTFP double   shim_floatdidf(int64_t a) { return (double)a; }
static DUST_SOFTFP float    shim_floatdisf(int64_t a) { return (float)a; }
static DUST_SOFTFP double   shim_floatundidf(uint64_t a) { return (double)a; }
static DUST_SOFTFP float    shim_floatundisf(uint64_t a) { return (float)a; }

typedef struct { double re, im; } dust_cpx_t;
static DUST_SOFTFP dust_cpx_t shim_divdc3(double a, double b, double c, double d) {
    double den = c * c + d * d;
    dust_cpx_t r = { den ? (a * c + b * d) / den : 0.0, den ? (b * c - a * d) / den : 0.0 };
    return r;
}
static DUST_SOFTFP double shim_cabs(dust_cpx_t z) { return hypot(z.re, z.im); }
static DUST_SOFTFP double shim_acos(double x) { return acos(x); }
static DUST_SOFTFP double shim_atan(double x) { return atan(x); }
static DUST_SOFTFP double shim_atan2(double y, double x) { return atan2(y, x); }
static DUST_SOFTFP double shim_ceil(double x) { return ceil(x); }
static DUST_SOFTFP double shim_cos(double x) { return cos(x); }
static DUST_SOFTFP double shim_floor(double x) { return floor(x); }
static DUST_SOFTFP double shim_fmod(double x, double y) { return fmod(x, y); }
static DUST_SOFTFP float  shim_fmodf(float x, float y) { return fmodf(x, y); }
static DUST_SOFTFP double shim_modf(double x, double *ip) { return modf(x, ip); }
static DUST_SOFTFP double shim_pow(double x, double y) { return pow(x, y); }
static DUST_SOFTFP double shim_sin(double x) { return sin(x); }
static DUST_SOFTFP double shim_tan(double x) { return tan(x); }
static DUST_SOFTFP double shim_trunc(double x) { return trunc(x); }
static DUST_SOFTFP float  shim_truncf(float x) { return truncf(x); }
static DUST_SOFTFP double shim_strtod(const char *s, char **e) { return strtod(s, e); }

/* Offline socket/process stubs */
static int   shim_enosys(void) { errno = ENOSYS; return -1; }
static void *shim_null_stub(void) { return NULL; }
static void  shim_void_stub(void) {}
static int   shim_zero_stub(void) { return 0; }

/* --------------------------------------------------------------------------
 * Symbol table export (all 205 symbols in 05_POSIX_LIBC_Z_ICONV)
 * -------------------------------------------------------------------------- */
static const dust_sym_t g_posix_syms[] = {
    { "__Block_copy",            (void *)shim_Block_copy },
    { "__Block_release",         (void *)shim_Block_release },
    { "__DefaultRuneLocale",     (void *)&g_DefaultRuneLocale },
    { "__NSConcreteStackBlock",  (void *)&g_NSConcreteStackBlock },
    { "__NSGetExecutablePath",   (void *)shim_NSGetExecutablePath },
    { "___assert_rtn",           (void *)shim_assert_rtn },
    { "___divdc3",               (void *)shim_divdc3 },
    { "___divdi3",               (void *)shim_divdi3 },
    { "___divmodsi4",            (void *)shim_divmodsi4 },
    { "___divsi3",               (void *)shim_divsi3 },
    { "___error",                (void *)shim_error },
    { "___fixdfdi",              (void *)shim_fixdfdi },
    { "___fixsfdi",              (void *)shim_fixsfdi },
    { "___fixunsdfdi",           (void *)shim_fixunsdfdi },
    { "___fixunssfdi",           (void *)shim_fixunssfdi },
    { "___floatdidf",            (void *)shim_floatdidf },
    { "___floatdisf",            (void *)shim_floatdisf },
    { "___floatundidf",          (void *)shim_floatundidf },
    { "___floatundisf",          (void *)shim_floatundisf },
    { "___maskrune",             (void *)shim_maskrune },
    { "___memcpy_chk",           (void *)shim_memcpy_chk },
    { "___memset_chk",           (void *)shim_memset_chk },
    { "___moddi3",               (void *)shim_moddi3 },
    { "___modsi3",               (void *)shim_modsi3 },
    { "___snprintf_chk",         (void *)shim_snprintf_chk },
    { "___sprintf_chk",          (void *)shim_sprintf_chk },
    { "___stack_chk_fail",       (void *)shim_stack_chk_fail },
    { "___stack_chk_guard",      (void *)&g_stack_chk_guard },
    { "___stderrp",              (void *)&g_stderrp },
    { "___stdoutp",              (void *)&g_stdoutp },
    { "___strcat_chk",           (void *)shim_strcat_chk },
    { "___strcpy_chk",           (void *)shim_strcpy_chk },
    { "___tolower",              (void *)shim_tolower_darwin },
    { "___udivdi3",              (void *)shim_udivdi3 },
    { "___udivmodsi4",           (void *)shim_udivmodsi4 },
    { "___udivsi3",              (void *)shim_udivsi3 },
    { "___umoddi3",              (void *)shim_umoddi3 },
    { "___umodsi3",              (void *)shim_umodsi3 },
    { "___vsnprintf_chk",        (void *)shim_vsnprintf_chk },
    { "__dispatch_main_q",       (void *)&g_dispatch_main_q },
    { "__exit",                  (void *)shim__exit },
    { "_abort",                  (void *)shim_abort },
    { "_accept",                 (void *)shim_enosys },
    { "_access",                 (void *)shim_access },
    { "_acos",                   (void *)shim_acos },
    { "_asl_log",                (void *)shim_asl_log },
    { "_atan",                   (void *)shim_atan },
    { "_atan2",                  (void *)shim_atan2 },
    { "_atoi",                   (void *)atoi },
    { "_backtrace",              (void *)shim_backtrace },
    { "_backtrace_symbols",      (void *)shim_backtrace_symbols },
    { "_bind",                   (void *)shim_enosys },
    { "_bsearch",                (void *)bsearch },
    { "_cabs",                   (void *)shim_cabs },
    { "_calloc",                 (void *)calloc },
    { "_ceil",                   (void *)shim_ceil },
    { "_chdir",                  (void *)shim_chdir },
    { "_chmod",                  (void *)shim_chmod },
    { "_close",                  (void *)shim_close },
    { "_closedir",               (void *)shim_closedir },
    { "_connect",                (void *)shim_enosys },
    { "_cos",                    (void *)shim_cos },
    { "_deflate",                (void *)deflate },
    { "_deflateEnd",             (void *)deflateEnd },
    { "_deflateInit2_",          (void *)deflateInit2_ },
    { "_dlclose",                (void *)shim_dlclose },
    { "_dlerror",                (void *)shim_dlerror },
    { "_dlopen",                 (void *)shim_dlopen },
    { "_dlsym",                  (void *)shim_dlsym },
    { "_dup2",                   (void *)shim_enosys },
    { "_execv",                  (void *)shim_enosys },
    { "_execve",                 (void *)shim_enosys },
    { "_exit",                   (void *)shim_exit },
    { "_fclose",                 (void *)fclose },
    { "_fcntl",                  (void *)shim_fcntl },
    { "_fflush",                 (void *)fflush },
    { "_fgets",                  (void *)fgets },
    { "_floor",                  (void *)shim_floor },
    { "_fmod",                   (void *)shim_fmod },
    { "_fmodf",                  (void *)shim_fmodf },
    { "_fopen",                  (void *)shim_fopen },
    { "_fopen$DARWIN_EXTSN",     (void *)shim_fopen },
    { "_fork",                   (void *)shim_enosys },
    { "_fprintf",                (void *)shim_fprintf },
    { "_fputc",                  (void *)fputc },
    { "_fputs",                  (void *)shim_fputs },
    { "_free",                   (void *)free },
    { "_freeaddrinfo",           (void *)shim_void_stub },
    { "_freeifaddrs",            (void *)shim_void_stub },
    { "_fstat",                  (void *)shim_fstat },
    { "_fsync",                  (void *)shim_fsync },
    { "_ftruncate",              (void *)shim_ftruncate },
    { "_fwrite",                 (void *)shim_fwrite },
    { "_getaddrinfo",            (void *)shim_enosys },
    { "_getcwd",                 (void *)shim_getcwd },
    { "_getdomainname",          (void *)shim_getdomainname },
    { "_getegid",                (void *)shim_getegid },
    { "_getenv",                 (void *)getenv },
    { "_geteuid",                (void *)shim_geteuid },
    { "_getfsstat",              (void *)shim_getfsstat },
    { "_gethostname",            (void *)shim_gethostname },
    { "_getifaddrs",             (void *)shim_enosys },
    { "_getloadavg",             (void *)shim_getloadavg },
    { "_getnameinfo",            (void *)shim_enosys },
    { "_getpagesize",            (void *)shim_getpagesize },
    { "_getpid",                 (void *)shim_getpid },
    { "_getprotobyname",         (void *)shim_null_stub },
    { "_getsockname",            (void *)shim_enosys },
    { "_getsockopt",             (void *)shim_enosys },
    { "_gettimeofday",           (void *)gettimeofday },
    { "_iconv",                  (void *)shim_iconv },
    { "_iconv_close",            (void *)shim_iconv_close },
    { "_iconv_open",             (void *)shim_iconv_open },
    { "_if_nametoindex",         (void *)shim_zero_stub },
    { "_inet_pton",              (void *)shim_zero_stub },
    { "_inflate",                (void *)inflate },
    { "_inflateEnd",             (void *)inflateEnd },
    { "_inflateInit2_",          (void *)inflateInit2_ },
    { "_ioctl",                  (void *)shim_ioctl },
    { "_kevent",                 (void *)shim_enosys },
    { "_kill",                   (void *)shim_enosys },
    { "_kqueue",                 (void *)shim_enosys },
    { "_listen",                 (void *)shim_enosys },
    { "_localtime_r",            (void *)localtime_r },
    { "_lseek",                  (void *)shim_lseek },
    { "_lstat",                  (void *)shim_stat },
    { "_malloc",                 (void *)malloc },
    { "_memchr",                 (void *)memchr },
    { "_memcmp",                 (void *)memcmp },
    { "_memcpy",                 (void *)memcpy },
    { "_memmove",                (void *)memmove },
    { "_memset",                 (void *)memset },
    { "_memset_pattern16",       (void *)shim_memset_pattern16 },
    { "_mkdir",                  (void *)shim_mkdir },
    { "_mkstemp",                (void *)mkstemp },
    { "_modf",                   (void *)shim_modf },
    { "_nanosleep",              (void *)shim_nanosleep },
    { "_open",                   (void *)shim_open },
    { "_opendir",                (void *)shim_opendir },
    { "_pipe",                   (void *)shim_enosys },
    { "_pow",                    (void *)shim_pow },
    { "_printf",                 (void *)shim_printf },
    { "_putchar",                (void *)putchar },
    { "_puts",                   (void *)shim_puts },
    { "_qsort",                  (void *)qsort },
    { "_raise",                  (void *)shim_zero_stub },
    { "_read",                   (void *)shim_read },
    { "_readdir",                (void *)shim_readdir },
    { "_readlink",               (void *)shim_readlink },
    { "_realloc",                (void *)realloc },
    { "_recv",                   (void *)shim_enosys },
    { "_recvfrom",               (void *)shim_enosys },
    { "_recvmsg",                (void *)shim_enosys },
    { "_rmdir",                  (void *)shim_rmdir },
    { "_select",                 (void *)shim_enosys },
    { "_send",                   (void *)shim_enosys },
    { "_sendmsg",                (void *)shim_enosys },
    { "_sendto",                 (void *)shim_enosys },
    { "_setenv",                 (void *)setenv },
    { "_setlocale",              (void *)shim_null_stub },
    { "_setpgid",                (void *)shim_enosys },
    { "_setsockopt",             (void *)shim_enosys },
    { "_shutdown",               (void *)shim_enosys },
    { "_sin",                    (void *)shim_sin },
    { "_sleep",                  (void *)sleep },
    { "_snprintf",               (void *)snprintf },
    { "_socket",                 (void *)shim_enosys },
    { "_sscanf",                 (void *)sscanf },
    { "_stat",                   (void *)shim_stat },
    { "_statfs",                 (void *)shim_statfs },
    { "_statvfs",                (void *)shim_statvfs },
    { "_stpcpy",                 (void *)stpcpy },
    { "_strchr",                 (void *)strchr },
    { "_strcmp",                 (void *)strcmp },
    { "_strcpy",                 (void *)strcpy },
    { "_strdup",                 (void *)strdup },
    { "_strerror",               (void *)strerror },
    { "_strftime",               (void *)strftime },
    { "_strlcat",                (void *)shim_strlcat },
    { "_strlcpy",                (void *)shim_strlcpy },
    { "_strlen",                 (void *)strlen },
    { "_strncmp",                (void *)strncmp },
    { "_strncpy",                (void *)strncpy },
    { "_strndup",                (void *)strndup },
    { "_strrchr",                (void *)strrchr },
    { "_strstr",                 (void *)strstr },
    { "_strtod",                 (void *)shim_strtod },
    { "_strtok_r",               (void *)strtok_r },
    { "_strtol",                 (void *)strtol },
    { "_strtoul",                (void *)strtoul },
    { "_sys_icache_invalidate",  (void *)shim_sys_icache_invalidate },
    { "_sysconf",                (void *)shim_sysconf },
    { "_sysctl",                 (void *)shim_sysctl },
    { "_sysctlbyname",           (void *)shim_sysctlbyname },
    { "_tan",                    (void *)shim_tan },
    { "_time",                   (void *)time },
    { "_trunc",                  (void *)shim_trunc },
    { "_truncf",                 (void *)shim_truncf },
    { "_uname",                  (void *)shim_uname },
    { "_unlink",                 (void *)shim_unlink },
    { "_utime",                  (void *)shim_utime },
    { "_vasprintf",              (void *)shim_vasprintf },
    { "_vfprintf",               (void *)shim_vfprintf },
    { "_waitpid",                (void *)shim_enosys },
    { "_write",                  (void *)shim_write },
};

const dust_sym_t *dust_get_posix_symbols(size_t *count) {
    if (!g_stderrp) g_stderrp = stderr;
    if (!g_stdoutp) g_stdoutp = stdout;
    if (count) *count = sizeof(g_posix_syms) / sizeof(g_posix_syms[0]);
    return g_posix_syms;
}
