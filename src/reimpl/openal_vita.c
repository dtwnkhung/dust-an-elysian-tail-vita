/*
 * openal_vita.c — Native PS Vita OpenAL 1.1 software mixer backed by sceAudioOut.
 *
 * Exports all 25 OpenAL 1.1 symbols imported by DAET_iOS (plus common helpers):
 * - 44.1 kHz stereo S16LE software mixer on a dedicated Vita audio thread
 * - Supports mono/stereo 8-bit and 16-bit PCM buffers, looping, gain, pitch, panning
 * - All float-taking functions marked DUST_SOFTFP (__attribute__((pcs("aapcs"))))
 * - Clean #ifndef __vita__ host stub mode for macOS/Linux unit testing
 */

#include "reimpl/openal_vita.h"
#include "reimpl/mem_profiler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <psp2/audioout.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#endif

typedef int8_t   ALboolean;
typedef char     ALchar;
typedef int32_t  ALint;
typedef uint32_t ALuint;
typedef int32_t  ALsizei;
typedef int32_t  ALenum;
typedef float    ALfloat;
typedef void     ALvoid;

typedef ALboolean ALCboolean;
typedef ALchar    ALCchar;
typedef ALint     ALCint;
typedef ALenum    ALCenum;
typedef struct ALCdevice_s  ALCdevice;
typedef struct ALCcontext_s ALCcontext;

/* OpenAL 1.1 enum constants */
#define AL_NONE              0
#define AL_FALSE             0
#define AL_TRUE              1
#define AL_NO_ERROR          0
#define AL_SOURCE_RELATIVE   0x202
#define AL_PITCH             0x1003
#define AL_POSITION          0x1004
#define AL_LOOPING           0x1007
#define AL_BUFFER            0x1009
#define AL_GAIN              0x100A
#define AL_SOURCE_STATE      0x1010
#define AL_INITIAL           0x1011
#define AL_PLAYING           0x1012
#define AL_PAUSED            0x1013
#define AL_STOPPED           0x1014
#define AL_BUFFERS_QUEUED    0x1015
#define AL_BUFFERS_PROCESSED 0x1016
#define AL_SEC_OFFSET        0x1024
#define AL_SAMPLE_OFFSET     0x1025
#define AL_BYTE_OFFSET       0x1026
#define AL_FORMAT_MONO8      0x1100
#define AL_FORMAT_MONO16     0x1101
#define AL_FORMAT_STEREO8    0x1102
#define AL_FORMAT_STEREO16   0x1103
#define AL_FREQUENCY         0x2001
#define AL_BITS              0x2002
#define AL_CHANNELS          0x2003
#define AL_SIZE              0x2004
#define AL_VENDOR            0xB001
#define AL_VERSION           0xB002
#define AL_RENDERER          0xB003
#define AL_EXTENSIONS        0xB004

#define DUST_AL_MAX_BUFFERS  2048
#define DUST_AL_MAX_SOURCES  48
#define DUST_AL_MAX_QUEUE    16
#define DUST_AL_MIX_RATE     48000 /* SCE_AUDIO_OUT_PORT_TYPE_MAIN requires 48 kHz */
#define DUST_AL_MIX_SAMPLES  1024

#define DUST_AL_POOL_BYTES   (36u * 1024u * 1024u)
#define DUST_AL_POOL_ALIGN   16u

typedef struct al_blk_hdr {
    size_t             size; /* payload size (16-byte aligned) */
    int                used;
    struct al_blk_hdr *next;
    struct al_blk_hdr *prev;
} al_blk_hdr_t;

typedef struct {
    int      in_use;
    int16_t *pcm;
    uint32_t pcm_cap;   /* allocated capacity in bytes (enables in-place reuse) */
    uint32_t frames;
    uint32_t channels;
    uint32_t freq;
    uint32_t byte_size;
    uint32_t bits;
} dust_al_buffer_t;

#ifdef __vita__
static SceUID        g_al_pool_uid   = -1;
#endif
static uint8_t      *g_al_pool_base  = NULL;
static size_t        g_al_pool_total = 0;
static al_blk_hdr_t *g_al_pool_head  = NULL;
static uint64_t      g_al_pool_used  = 0;
static uint64_t      g_al_pool_peak  = 0;
static uint32_t      g_al_buf_active = 0;

static void al_report_metrics_locked(void) {
    dust_mem_report_openal(g_al_pool_total, g_al_pool_used, g_al_pool_peak, g_al_buf_active);
}

static void al_pool_init_locked(void) {
    if (g_al_pool_base) return;
    size_t want = DUST_AL_POOL_BYTES;
#ifdef __vita__
    SceUID uid = sceKernelAllocMemBlock("dust_al_pcm", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                        (SceSize)want, NULL);
    if (uid < 0) {
        want = 12u * 1024u * 1024u;
        uid = sceKernelAllocMemBlock("dust_al_pcm", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                     (SceSize)want, NULL);
    }
    if (uid >= 0) {
        void *base = NULL;
        if (sceKernelGetMemBlockBase(uid, &base) >= 0 && base) {
            g_al_pool_uid = uid;
            g_al_pool_base = (uint8_t *)base;
            g_al_pool_total = want;
        } else {
            sceKernelFreeMemBlock(uid);
        }
    }
#else
    g_al_pool_base = (uint8_t *)malloc(want);
    if (g_al_pool_base) g_al_pool_total = want;
#endif
    if (g_al_pool_base && g_al_pool_total > sizeof(al_blk_hdr_t) + 64u) {
        g_al_pool_head = (al_blk_hdr_t *)g_al_pool_base;
        g_al_pool_head->size = g_al_pool_total - sizeof(al_blk_hdr_t);
        g_al_pool_head->used = 0;
        g_al_pool_head->next = NULL;
        g_al_pool_head->prev = NULL;
        dust_log("[OpenAL] Dedicated PCM pool ready: %.2f MB\n",
                 (double)g_al_pool_total / (1024.0 * 1024.0));
    }
    al_report_metrics_locked();
}

static void al_pool_destroy_locked(void) {
    if (!g_al_pool_base) return;
#ifdef __vita__
    if (g_al_pool_uid >= 0) {
        sceKernelFreeMemBlock(g_al_pool_uid);
        g_al_pool_uid = -1;
    }
#else
    free(g_al_pool_base);
#endif
    g_al_pool_base = NULL;
    g_al_pool_head = NULL;
    g_al_pool_total = 0;
    g_al_pool_used = 0;
    g_al_buf_active = 0;
    al_report_metrics_locked();
}

static int al_pool_owns(const void *ptr) {
    if (!g_al_pool_base || !ptr) return 0;
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t b = (uintptr_t)g_al_pool_base;
    return (p >= b && p < b + g_al_pool_total);
}

static void *al_pool_alloc_locked(size_t bytes) {
    if (bytes == 0) return NULL;
    size_t req = (bytes + (DUST_AL_POOL_ALIGN - 1u)) & ~(size_t)(DUST_AL_POOL_ALIGN - 1u);
    if (!g_al_pool_base) al_pool_init_locked();

    /* First-fit search in dedicated PCM pool */
    for (al_blk_hdr_t *cur = g_al_pool_head; cur != NULL; cur = cur->next) {
        if (!cur->used && cur->size >= req) {
            if (cur->size >= req + sizeof(al_blk_hdr_t) + 64u) {
                al_blk_hdr_t *split = (al_blk_hdr_t *)((uint8_t *)(cur + 1) + req);
                split->size = cur->size - req - sizeof(al_blk_hdr_t);
                split->used = 0;
                split->next = cur->next;
                split->prev = cur;
                if (cur->next) cur->next->prev = split;
                cur->next = split;
                cur->size = req;
            }
            cur->used = 1;
            g_al_pool_used += cur->size;
            if (g_al_pool_used > g_al_pool_peak) g_al_pool_peak = g_al_pool_used;
            al_report_metrics_locked();
            return (void *)(cur + 1);
        }
    }

    /* Fallback to heap if 32 MB pool is momentarily full */
    void *fb = malloc(req);
    if (fb) {
        g_al_pool_used += req;
        if (g_al_pool_used > g_al_pool_peak) g_al_pool_peak = g_al_pool_used;
        al_report_metrics_locked();
    }
    return fb;
}

static void al_pool_free_locked(void *ptr, uint32_t fallback_cap) {
    if (!ptr) return;
    if (!al_pool_owns(ptr)) {
        free(ptr);
        if (g_al_pool_used >= fallback_cap) g_al_pool_used -= fallback_cap;
        else g_al_pool_used = 0;
        al_report_metrics_locked();
        return;
    }

    al_blk_hdr_t *cur = ((al_blk_hdr_t *)ptr) - 1;
    if (!cur->used) return;
    cur->used = 0;
    if (g_al_pool_used >= cur->size) g_al_pool_used -= cur->size;
    else g_al_pool_used = 0;

    /* Coalesce with next free neighbor */
    if (cur->next && !cur->next->used) {
        al_blk_hdr_t *nxt = cur->next;
        cur->size += sizeof(al_blk_hdr_t) + nxt->size;
        cur->next = nxt->next;
        if (nxt->next) nxt->next->prev = cur;
    }
    /* Coalesce with previous free neighbor */
    if (cur->prev && !cur->prev->used) {
        al_blk_hdr_t *prv = cur->prev;
        prv->size += sizeof(al_blk_hdr_t) + cur->size;
        prv->next = cur->next;
        if (cur->next) cur->next->prev = prv;
    }
    al_report_metrics_locked();
}

typedef struct {
    int       in_use;
    ALenum    state;
    ALfloat   gain;
    ALfloat   pitch;
    ALfloat   pan;       /* Derived from AL_POSITION.x in [-1.0, +1.0] */
    ALboolean looping;
    ALuint    queue[DUST_AL_MAX_QUEUE];
    uint32_t  q_count;
    uint32_t  q_idx;
    double    frame_pos;
} dust_al_source_t;

static dust_al_buffer_t g_bufs[DUST_AL_MAX_BUFFERS];
static dust_al_source_t g_srcs[DUST_AL_MAX_SOURCES];
static ALfloat          g_listener_gain = 1.0f;
static ALfloat          g_listener_pos[3] = { 0.0f, 0.0f, 0.0f };
static ALenum           g_distance_model = 0xD001; /* AL_INVERSE_DISTANCE */

static int g_al_inited = 0;
static volatile int g_al_running = 0;
static volatile int g_al_suspended = 0;
static int g_dev_sentinel = 0x4455414C;
static int g_ctx_sentinel = 0x44554358;

#ifdef __vita__
static SceKernelLwMutexWork g_al_mtx;
static SceUID g_al_thread = -1;
static int g_al_port = -1;

static inline void al_lock(void) {
    if (g_al_inited) sceKernelLockLwMutex(&g_al_mtx, 1, NULL);
}
static inline void al_unlock(void) {
    if (g_al_inited) sceKernelUnlockLwMutex(&g_al_mtx, 1);
}
#else
static inline void al_lock(void) {}
static inline void al_unlock(void) {}
#endif

#ifdef __vita__
static int al_mixer_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    static int32_t mix_acc[DUST_AL_MIX_SAMPLES * 2];
    static int16_t out_buf[2][DUST_AL_MIX_SAMPLES * 2];
    int bank = 0;

    g_al_port = sceAudioOutOpenPort(
        SCE_AUDIO_OUT_PORT_TYPE_MAIN,
        DUST_AL_MIX_SAMPLES,
        DUST_AL_MIX_RATE,
        SCE_AUDIO_OUT_MODE_STEREO
    );
    if (g_al_port < 0) {
        dust_log("[OpenAL] sceAudioOutOpenPort failed: 0x%08x", (unsigned)g_al_port);
        return -1;
    }

    int vols[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(g_al_port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vols);

    while (g_al_running) {
        memset(mix_acc, 0, sizeof(mix_acc));

        if (!g_al_suspended) {
            al_lock();
            float master = g_listener_gain;
            if (master < 0.0f) master = 0.0f;
            if (master > 2.0f) master = 2.0f;

            for (int s = 1; s < DUST_AL_MAX_SOURCES; s++) {
                dust_al_source_t *src = &g_srcs[s];
                if (!src->in_use || src->state != AL_PLAYING || src->q_count == 0) {
                    continue;
                }

                float vol = src->gain * master;
                if (vol < 0.0f) vol = 0.0f;
                if (vol > 2.0f) vol = 2.0f;

                float pan = src->pan;
                if (pan < -1.0f) pan = -1.0f;
                if (pan > 1.0f)  pan = 1.0f;
                float gain_l = vol * (pan <= 0.0f ? 1.0f : (1.0f - pan));
                float gain_r = vol * (pan >= 0.0f ? 1.0f : (1.0f + pan));

                float pitch = (src->pitch > 0.01f) ? src->pitch : 1.0f;
                int32_t gl_q15 = (int32_t)(gain_l * 32768.0f);
                int32_t gr_q15 = (int32_t)(gain_r * 32768.0f);

                int i = 0;
                while (i < DUST_AL_MIX_SAMPLES) {
                    if (src->q_idx >= src->q_count) {
                        if (src->looping && src->q_count > 0) {
                            src->q_idx = 0;
                            src->frame_pos = 0.0;
                        } else {
                            src->state = AL_STOPPED;
                            break;
                        }
                    }

                    ALuint bid = src->queue[src->q_idx];
                    if (bid == 0 || bid >= DUST_AL_MAX_BUFFERS ||
                        !g_bufs[bid].in_use || !g_bufs[bid].pcm || g_bufs[bid].frames == 0) {
                        src->q_idx++;
                        src->frame_pos = 0.0;
                        continue;
                    }

                    dust_al_buffer_t *b = &g_bufs[bid];
                    uint32_t frames = b->frames;
                    uint64_t pos_q16 = (uint64_t)(src->frame_pos * 65536.0);
                    uint64_t limit_q16 = (uint64_t)frames << 16;
                    if (pos_q16 >= limit_q16) {
                        src->q_idx++;
                        src->frame_pos = 0.0;
                        continue;
                    }
                    uint64_t step_q16 = (uint64_t)((((double)b->freq / (double)DUST_AL_MIX_RATE) * (double)pitch) * 65536.0);
                    if (step_q16 == 0) step_q16 = 1;

                    const int16_t *pcm = b->pcm;
                    if (b->channels == 2) {
                        for (; i < DUST_AL_MIX_SAMPLES && pos_q16 < limit_q16; i++, pos_q16 += step_q16) {
                            uint32_t idx = (uint32_t)(pos_q16 >> 16);
                            mix_acc[i * 2]     += ((int32_t)pcm[idx * 2]     * gl_q15) >> 15;
                            mix_acc[i * 2 + 1] += ((int32_t)pcm[idx * 2 + 1] * gr_q15) >> 15;
                        }
                    } else {
                        for (; i < DUST_AL_MIX_SAMPLES && pos_q16 < limit_q16; i++, pos_q16 += step_q16) {
                            int32_t s16 = (int32_t)pcm[(uint32_t)(pos_q16 >> 16)];
                            mix_acc[i * 2]     += (s16 * gl_q15) >> 15;
                            mix_acc[i * 2 + 1] += (s16 * gr_q15) >> 15;
                        }
                    }

                    if (pos_q16 >= limit_q16) {
                        src->q_idx++;
                        src->frame_pos = 0.0;
                    } else {
                        src->frame_pos = (double)pos_q16 * (1.0 / 65536.0);
                    }
                }
            }
            al_unlock();
        }

        int16_t *dst = out_buf[bank];
        for (int i = 0; i < DUST_AL_MIX_SAMPLES * 2; i++) {
            int32_t v = mix_acc[i];
            if (v > 32767) v = 32767;
            else if (v < -32768) v = -32768;
            dst[i] = (int16_t)v;
        }
        sceAudioOutOutput(g_al_port, dst);
        bank ^= 1;
    }

    if (g_al_port >= 0) {
        sceAudioOutReleasePort(g_al_port);
        g_al_port = -1;
    }
    return 0;
}
#endif

/* ============================================================================
 * Lifecycle hooks
 * ============================================================================ */

int dust_openal_init(void) {
    if (g_al_inited) {
        return 0;
    }
    memset(g_bufs, 0, sizeof(g_bufs));
    memset(g_srcs, 0, sizeof(g_srcs));
    g_listener_gain = 1.0f;
    g_listener_pos[0] = g_listener_pos[1] = g_listener_pos[2] = 0.0f;
    g_al_suspended = 0;

#ifdef __vita__
    sceKernelCreateLwMutex(&g_al_mtx, "dust_openal_mtx", 0, 0, NULL);
    g_al_inited = 1;
    g_al_running = 1;
    g_al_thread = sceKernelCreateThread("dust_openal_mix", al_mixer_thread, 0x60, 0x10000, 0,
                                        SCE_KERNEL_CPU_MASK_USER_1, NULL);
    if (g_al_thread >= 0) {
        sceKernelStartThread(g_al_thread, 0, NULL);
        dust_log("[OpenAL] Mixer started (%d Hz stereo S16LE, %d sources)", DUST_AL_MIX_RATE, DUST_AL_MAX_SOURCES);
    } else {
        dust_log("[OpenAL] Failed to create mixer thread: 0x%08x", (unsigned)g_al_thread);
    }
#else
    g_al_inited = 1;
    g_al_running = 1;
    dust_log("[OpenAL] Host stub initialized (%d Hz)", DUST_AL_MIX_RATE);
#endif
    al_lock();
    al_pool_init_locked();
    al_unlock();
    return 0;
}

void dust_openal_shutdown(void) {
    if (!g_al_inited) {
        return;
    }
    g_al_running = 0;
#ifdef __vita__
    if (g_al_thread >= 0) {
        SceUInt timeout = 500000;
        sceKernelWaitThreadEnd(g_al_thread, NULL, &timeout);
        sceKernelDeleteThread(g_al_thread);
        g_al_thread = -1;
    }
#endif
    al_lock();
    for (int i = 1; i < DUST_AL_MAX_BUFFERS; i++) {
        if (g_bufs[i].in_use) {
            al_pool_free_locked(g_bufs[i].pcm, g_bufs[i].pcm_cap);
            memset(&g_bufs[i], 0, sizeof(g_bufs[i]));
        }
    }
    memset(g_srcs, 0, sizeof(g_srcs));
    al_pool_destroy_locked();
    al_unlock();

#ifdef __vita__
    sceKernelDeleteLwMutex(&g_al_mtx);
#endif
    g_al_inited = 0;
}

/* ============================================================================
 * ALC API (8 imported symbols)
 * ============================================================================ */

static ALCdevice *shim_alcOpenDevice(const ALCchar *devicename) {
    (void)devicename;
    if (!g_al_inited) {
        dust_openal_init();
    }
    return (ALCdevice *)&g_dev_sentinel;
}

static ALCcontext *shim_alcCreateContext(ALCdevice *device, const ALCint *attrlist) {
    (void)device;
    (void)attrlist;
    return (ALCcontext *)&g_ctx_sentinel;
}

static ALCboolean shim_alcMakeContextCurrent(ALCcontext *context) {
    (void)context;
    return AL_TRUE;
}

static void shim_alcProcessContext(ALCcontext *context) {
    (void)context;
    g_al_suspended = 0;
}

static void shim_alcSuspendContext(ALCcontext *context) {
    (void)context;
    g_al_suspended = 1;
}

static void shim_alcDestroyContext(ALCcontext *context) {
    (void)context;
}

static ALCboolean shim_alcCloseDevice(ALCdevice *device) {
    (void)device;
    dust_openal_shutdown();
    return AL_TRUE;
}

static ALCenum shim_alcGetError(ALCdevice *device) {
    (void)device;
    return AL_NO_ERROR;
}

/* ============================================================================
 * AL Buffers (5 imported symbols)
 * ============================================================================ */

static void shim_alGenBuffers(ALsizei n, ALuint *buffers) {
    if (!buffers || n <= 0) return;
    if (!g_al_inited) dust_openal_init();
    al_lock();
    for (ALsizei k = 0; k < n; k++) {
        buffers[k] = 0;
        for (ALuint i = 1; i < DUST_AL_MAX_BUFFERS; i++) {
            if (!g_bufs[i].in_use) {
                memset(&g_bufs[i], 0, sizeof(dust_al_buffer_t));
                g_bufs[i].in_use = 1;
                buffers[k] = i;
                break;
            }
        }
    }
    al_unlock();
}

static void shim_alDeleteBuffers(ALsizei n, const ALuint *buffers) {
    if (!buffers || n <= 0) return;
    uint64_t t0 = dust_prof_now_us();
    al_lock();
    for (ALsizei k = 0; k < n; k++) {
        ALuint id = buffers[k];
        if (id > 0 && id < DUST_AL_MAX_BUFFERS && g_bufs[id].in_use) {
            /* Detach any source referencing this buffer */
            for (int s = 1; s < DUST_AL_MAX_SOURCES; s++) {
                if (g_srcs[s].in_use && g_srcs[s].q_count > 0 &&
                    g_srcs[s].queue[g_srcs[s].q_idx] == id) {
                    g_srcs[s].state = AL_STOPPED;
                }
            }
            if (g_bufs[id].pcm) {
                al_pool_free_locked(g_bufs[id].pcm, g_bufs[id].pcm_cap);
                if (g_al_buf_active > 0) g_al_buf_active--;
            }
            memset(&g_bufs[id], 0, sizeof(dust_al_buffer_t));
        }
    }
    al_report_metrics_locked();
    al_unlock();
    dust_prof_add_al((uint32_t)(dust_prof_now_us() - t0), 0u);
}

static ALboolean shim_alIsBuffer(ALuint id) {
    return (id > 0 && id < DUST_AL_MAX_BUFFERS && g_bufs[id].in_use) ? AL_TRUE : AL_FALSE;
}

static void shim_alBufferData(ALuint id, ALenum format, const ALvoid *data, ALsizei size, ALsizei freq) {
    if (id == 0 || id >= DUST_AL_MAX_BUFFERS || !data || size <= 0 || freq <= 0) {
        return;
    }
    uint32_t ch   = (format == AL_FORMAT_STEREO8 || format == AL_FORMAT_STEREO16) ? 2u : 1u;
    uint32_t bits = (format == AL_FORMAT_MONO8   || format == AL_FORMAT_STEREO8)  ? 8u : 16u;
    uint32_t samples = (uint32_t)size / (bits / 8u);
    if (samples == 0) return;
    size_t need_bytes = (size_t)samples * sizeof(int16_t);
    size_t aligned_bytes = (need_bytes + (DUST_AL_POOL_ALIGN - 1u)) & ~(size_t)(DUST_AL_POOL_ALIGN - 1u);

    uint64_t t0 = dust_prof_now_us();
    al_lock();
    if (!g_bufs[id].in_use) {
        al_unlock();
        return;
    }

    /* Stop any source currently reading this buffer before mutating it */
    for (int s = 1; s < DUST_AL_MAX_SOURCES; s++) {
        if (g_srcs[s].in_use && g_srcs[s].q_count > 0 &&
            g_srcs[s].queue[g_srcs[s].q_idx] == id) {
            g_srcs[s].state = AL_STOPPED;
        }
    }

    /* Zero-double-peak replacement: reuse existing slot if large enough,
     * otherwise free old PCM BEFORE allocating the new block. */
    int16_t *pcm = NULL;
    uint32_t cap = 0;
    if (g_bufs[id].pcm && g_bufs[id].pcm_cap >= aligned_bytes) {
        pcm = g_bufs[id].pcm;
        cap = g_bufs[id].pcm_cap;
    } else {
        if (g_bufs[id].pcm) {
            al_pool_free_locked(g_bufs[id].pcm, g_bufs[id].pcm_cap);
            g_bufs[id].pcm = NULL;
            g_bufs[id].pcm_cap = 0;
            if (g_al_buf_active > 0) g_al_buf_active--;
        }
        pcm = (int16_t *)al_pool_alloc_locked(aligned_bytes);
        if (!pcm) {
            al_unlock();
            return;
        }
        cap = (uint32_t)aligned_bytes;
        g_al_buf_active++;
    }

    if (bits == 16) {
        memcpy(pcm, data, need_bytes);
    } else {
        const uint8_t *u8 = (const uint8_t *)data;
        for (uint32_t i = 0; i < samples; i++) {
            pcm[i] = (int16_t)(((int)u8[i] - 128) << 8);
        }
    }

    g_bufs[id].pcm       = pcm;
    g_bufs[id].pcm_cap   = cap;
    g_bufs[id].channels  = ch;
    g_bufs[id].bits      = bits;
    g_bufs[id].freq      = (uint32_t)freq;
    g_bufs[id].frames    = samples / ch;
    g_bufs[id].byte_size = (uint32_t)size;
    al_report_metrics_locked();
    al_unlock();
    dust_prof_add_al((uint32_t)(dust_prof_now_us() - t0), (uint32_t)need_bytes);
}

static void shim_alGetBufferi(ALuint id, ALenum param, ALint *value) {
    if (!value) return;
    *value = 0;
    if (id == 0 || id >= DUST_AL_MAX_BUFFERS) return;
    al_lock();
    if (g_bufs[id].in_use) {
        switch (param) {
            case AL_FREQUENCY: *value = (ALint)g_bufs[id].freq; break;
            case AL_BITS:      *value = (ALint)g_bufs[id].bits; break;
            case AL_CHANNELS:  *value = (ALint)g_bufs[id].channels; break;
            case AL_SIZE:      *value = (ALint)g_bufs[id].byte_size; break;
            default: break;
        }
    }
    al_unlock();
}

/* ============================================================================
 * AL Sources (8 imported symbols + helpers)
 * ============================================================================ */

static void shim_alGenSources(ALsizei n, ALuint *sources) {
    if (!sources || n <= 0) return;
    if (!g_al_inited) dust_openal_init();
    al_lock();
    for (ALsizei k = 0; k < n; k++) {
        sources[k] = 0;
        for (ALuint i = 1; i < DUST_AL_MAX_SOURCES; i++) {
            if (!g_srcs[i].in_use) {
                memset(&g_srcs[i], 0, sizeof(dust_al_source_t));
                g_srcs[i].in_use = 1;
                g_srcs[i].state  = AL_INITIAL;
                g_srcs[i].gain   = 1.0f;
                g_srcs[i].pitch  = 1.0f;
                g_srcs[i].pan    = 0.0f;
                sources[k] = i;
                break;
            }
        }
    }
    al_unlock();
}

static void shim_alDeleteSources(ALsizei n, const ALuint *sources) {
    if (!sources || n <= 0) return;
    al_lock();
    for (ALsizei k = 0; k < n; k++) {
        ALuint id = sources[k];
        if (id > 0 && id < DUST_AL_MAX_SOURCES) {
            memset(&g_srcs[id], 0, sizeof(dust_al_source_t));
        }
    }
    al_unlock();
}

static void shim_alSourcei(ALuint id, ALenum param, ALint value) {
    if (id == 0 || id >= DUST_AL_MAX_SOURCES) return;
    al_lock();
    if (g_srcs[id].in_use) {
        if (param == AL_LOOPING) {
            g_srcs[id].looping = value ? AL_TRUE : AL_FALSE;
        } else if (param == AL_BUFFER) {
            g_srcs[id].q_count   = (value > 0) ? 1u : 0u;
            g_srcs[id].queue[0]  = (ALuint)value;
            g_srcs[id].q_idx     = 0;
            g_srcs[id].frame_pos = 0.0;
        }
    }
    al_unlock();
}

static DUST_SOFTFP void shim_alSourcef(ALuint id, ALenum param, ALfloat value) {
    if (id == 0 || id >= DUST_AL_MAX_SOURCES) return;
    al_lock();
    if (g_srcs[id].in_use) {
        if (param == AL_GAIN) {
            g_srcs[id].gain = value;
        } else if (param == AL_PITCH) {
            g_srcs[id].pitch = value;
        }
    }
    al_unlock();
}

static DUST_SOFTFP void shim_alSource3f(ALuint id, ALenum param, ALfloat v1, ALfloat v2, ALfloat v3) {
    (void)v2;
    (void)v3;
    if (id == 0 || id >= DUST_AL_MAX_SOURCES) return;
    al_lock();
    if (g_srcs[id].in_use && param == AL_POSITION) {
        float pan = v1;
        if (pan < -1.0f) pan = -1.0f;
        if (pan > 1.0f)  pan = 1.0f;
        g_srcs[id].pan = pan;
    }
    al_unlock();
}

static void shim_alSourcePlay(ALuint id) {
    if (id == 0 || id >= DUST_AL_MAX_SOURCES) return;
    al_lock();
    if (g_srcs[id].in_use) {
        if (g_srcs[id].state != AL_PAUSED) {
            g_srcs[id].q_idx = 0;
            g_srcs[id].frame_pos = 0.0;
        }
        g_srcs[id].state = AL_PLAYING;
    }
    al_unlock();
}

static void shim_alSourcePause(ALuint id) {
    if (id == 0 || id >= DUST_AL_MAX_SOURCES) return;
    al_lock();
    if (g_srcs[id].in_use && g_srcs[id].state == AL_PLAYING) {
        g_srcs[id].state = AL_PAUSED;
    }
    al_unlock();
}

static void shim_alSourceStop(ALuint id) {
    if (id == 0 || id >= DUST_AL_MAX_SOURCES) return;
    al_lock();
    if (g_srcs[id].in_use) {
        g_srcs[id].state     = AL_STOPPED;
        g_srcs[id].q_idx     = 0;
        g_srcs[id].frame_pos = 0.0;
    }
    al_unlock();
}

static void shim_alGetSourcei(ALuint id, ALenum param, ALint *value) {
    if (!value) return;
    *value = 0;
    if (id == 0 || id >= DUST_AL_MAX_SOURCES) return;
    al_lock();
    if (g_srcs[id].in_use) {
        dust_al_source_t *s = &g_srcs[id];
        switch (param) {
            case AL_SOURCE_STATE:      *value = s->state; break;
            case AL_LOOPING:           *value = s->looping; break;
            case AL_BUFFER:            *value = (s->q_count > 0) ? (ALint)s->queue[0] : 0; break;
            case AL_BUFFERS_QUEUED:    *value = (ALint)s->q_count; break;
            case AL_BUFFERS_PROCESSED: *value = (ALint)s->q_idx; break;
            case AL_SAMPLE_OFFSET:     *value = (ALint)s->frame_pos; break;
            case AL_BYTE_OFFSET:       *value = (ALint)s->frame_pos * 4; break;
            default: break;
        }
    }
    al_unlock();
}

/* ============================================================================
 * AL Global & Listener (4 imported symbols)
 * ============================================================================ */

static void shim_alDistanceModel(ALenum model) {
    g_distance_model = model;
}

static DUST_SOFTFP void shim_alGetListener3f(ALenum param, ALfloat *v1, ALfloat *v2, ALfloat *v3) {
    if (param == AL_POSITION) {
        if (v1) *v1 = g_listener_pos[0];
        if (v2) *v2 = g_listener_pos[1];
        if (v3) *v3 = g_listener_pos[2];
    } else {
        if (v1) *v1 = 0.0f;
        if (v2) *v2 = 0.0f;
        if (v3) *v3 = 0.0f;
    }
}

static DUST_SOFTFP void shim_alListenerf(ALenum param, ALfloat value) {
    if (param == AL_GAIN) {
        g_listener_gain = value;
    }
}

static ALenum shim_alGetError(void) {
    return AL_NO_ERROR;
}

static const ALchar *shim_alGetString(ALenum param) {
    switch (param) {
        case AL_VENDOR:     return "DustVita";
        case AL_VERSION:    return "1.1";
        case AL_RENDERER:   return "PS Vita sceAudioOut";
        case AL_EXTENSIONS: return "";
        default:            return "";
    }
}

/* ============================================================================
 * Exported Symbol Table (all 25 imported OpenAL 1.1 symbols + extras)
 * ============================================================================ */

/* macOS/iOS OpenAL mixer output rate & AudioToolbox stubs (MonoGame / Xamarin.iOS) */
static DUST_SOFTFP double shim_alcMacOSXMixerOutputRate(void) {
    return 48000.0;
}

static int32_t shim_audio_toolbox_ok(void) {
    return 0; /* noErr */
}

static int32_t shim_audio_session_get_prop(uint32_t inID, uint32_t *ioDataSize, void *outData) {
    (void)inID;
    if (outData && ioDataSize && *ioDataSize > 0) {
        memset(outData, 0, *ioDataSize);
    }
    return 0;
}

static int32_t shim_ext_audio_file_read(void *inExtAudioFile, uint32_t *ioNumberFrames, void *ioData) {
    (void)inExtAudioFile; (void)ioData;
    if (ioNumberFrames) *ioNumberFrames = 0;
    return 0;
}

static const dust_sym_t g_openal_symbols[] = {
    /* ALC (8) */
    { "_alcOpenDevice",          (void *)shim_alcOpenDevice },
    { "_alcCreateContext",       (void *)shim_alcCreateContext },
    { "_alcMakeContextCurrent",  (void *)shim_alcMakeContextCurrent },
    { "_alcProcessContext",      (void *)shim_alcProcessContext },
    { "_alcSuspendContext",      (void *)shim_alcSuspendContext },
    { "_alcDestroyContext",      (void *)shim_alcDestroyContext },
    { "_alcCloseDevice",         (void *)shim_alcCloseDevice },
    { "_alcGetError",            (void *)shim_alcGetError },
    /* AL Buffers (5) */
    { "_alGenBuffers",           (void *)shim_alGenBuffers },
    { "_alDeleteBuffers",        (void *)shim_alDeleteBuffers },
    { "_alIsBuffer",             (void *)shim_alIsBuffer },
    { "_alBufferData",           (void *)shim_alBufferData },
    { "_alGetBufferi",           (void *)shim_alGetBufferi },
    /* AL Sources (8) */
    { "_alGenSources",           (void *)shim_alGenSources },
    { "_alSourcei",              (void *)shim_alSourcei },
    { "_alSourcef",              (void *)shim_alSourcef },
    { "_alSource3f",             (void *)shim_alSource3f },
    { "_alSourcePlay",           (void *)shim_alSourcePlay },
    { "_alSourcePause",          (void *)shim_alSourcePause },
    { "_alSourceStop",           (void *)shim_alSourceStop },
    { "_alGetSourcei",           (void *)shim_alGetSourcei },
    /* AL Global & Listener (4) */
    { "_alDistanceModel",        (void *)shim_alDistanceModel },
    { "_alGetListener3f",        (void *)shim_alGetListener3f },
    { "_alGetError",             (void *)shim_alGetError },
    { "_alGetString",            (void *)shim_alGetString },
    /* Extra helpers */
    { "_alDeleteSources",                (void *)shim_alDeleteSources },
    { "_alListenerf",                    (void *)shim_alListenerf },
    { "_alcMacOSXMixerOutputRate",       (void *)shim_alcMacOSXMixerOutputRate },
    /* AudioToolbox P/Invokes from Xamarin.iOS */
    { "_AudioSessionInitialize",         (void *)shim_audio_toolbox_ok },
    { "_AudioSessionSetActive",          (void *)shim_audio_toolbox_ok },
    { "_AudioSessionGetProperty",        (void *)shim_audio_session_get_prop },
    { "_AudioFileClose",                 (void *)shim_audio_toolbox_ok },
    { "_AudioFileStreamOpen",            (void *)shim_audio_toolbox_ok },
    { "_AudioFileStreamParseBytes",      (void *)shim_audio_toolbox_ok },
    { "_AudioFileStreamGetPropertyInfo", (void *)shim_audio_toolbox_ok },
    { "_AudioFileStreamGetProperty",     (void *)shim_audio_toolbox_ok },
    { "_AudioFileStreamClose",           (void *)shim_audio_toolbox_ok },
    { "_AudioFormatGetProperty",         (void *)shim_audio_toolbox_ok },
    { "_ExtAudioFileOpenURL",            (void *)shim_audio_toolbox_ok },
    { "_ExtAudioFileGetProperty",        (void *)shim_audio_toolbox_ok },
    { "_ExtAudioFileSetProperty",        (void *)shim_audio_toolbox_ok },
    { "_ExtAudioFileRead",               (void *)shim_ext_audio_file_read },
    { "_ExtAudioFileDispose",            (void *)shim_audio_toolbox_ok },
};

const dust_sym_t *dust_get_openal_symbols(size_t *count) {
    if (count) {
        *count = sizeof(g_openal_symbols) / sizeof(g_openal_symbols[0]);
    }
    return g_openal_symbols;
}
