/*
 * macho_loader.c — 32-bit ARMv7 Mach-O loader & LC_DYLD_INFO_ONLY relocator
 *
 * Supports:
 *   - Thin 32-bit ARMv7 Mach-O (MH_MAGIC = 0xfeedface, CPU_TYPE_ARM = 12)
 *   - Fat / Universal Mach-O auto-slicing (FAT_MAGIC = 0xcafebabe / 0xbebafeca)
 *   - Single contiguous RWX allocation via kubridge (kuKernelAllocMemBlock /
 *     kuKernelMemProtect) preserving exact relative offsets between __TEXT & __DATA
 *   - Complete LC_DYLD_INFO_ONLY bytecode interpreter for rebase, bind, weak_bind,
 *     and eager lazy_bind
 *   - __DATA,__mod_init_func constructor execution & LC_MAIN entry resolution
 *   - Cache flush via kuKernelFlushCaches
 */
#include "loader/macho_loader.h"
#include "loader/dyld_resolver.h"
#include "loader/abi_bridge.h"
#include "dust_sym.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/kernel/sysmem.h>
#include <kubridge.h>
#endif

/* --------------------------------------------------------------------------
 * Self-contained Mach-O 32-bit structures & constants (portable Vita + Host)
 * -------------------------------------------------------------------------- */
#define MACHO_FAT_MAGIC        0xcafebabeu
#define MACHO_FAT_CIGAM        0xbebafecau
#define MACHO_MH_MAGIC         0xfeedfaceu
#define MACHO_CPU_TYPE_ARM     12

#define MACHO_LC_REQ_DYLD      0x80000000u
#define MACHO_LC_SEGMENT       0x00000001u
#define MACHO_LC_SYMTAB        0x00000002u
#define MACHO_LC_DYSYMTAB      0x0000000bu
#define MACHO_LC_ENCRYPTION    0x00000021u
#define MACHO_LC_DYLD_INFO     0x00000022u
#define MACHO_LC_DYLD_INFO_ONLY (0x00000022u | MACHO_LC_REQ_DYLD)
#define MACHO_LC_MAIN          (0x00000028u | MACHO_LC_REQ_DYLD)

/* Rebase types & opcodes */
#define REBASE_TYPE_POINTER                                 1
#define REBASE_TYPE_TEXT_ABSOLUTE32                         2
#define REBASE_TYPE_TEXT_PCREL32                            3

#define REBASE_OPCODE_MASK                                  0xF0
#define REBASE_IMMEDIATE_MASK                               0x0F
#define REBASE_OPCODE_DONE                                  0x00
#define REBASE_OPCODE_SET_TYPE_IMM                          0x10
#define REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB           0x20
#define REBASE_OPCODE_ADD_ADDR_ULEB                         0x30
#define REBASE_OPCODE_ADD_ADDR_IMM_SCALED                   0x40
#define REBASE_OPCODE_DO_REBASE_IMM_TIMES                   0x50
#define REBASE_OPCODE_DO_REBASE_ULEB_TIMES                  0x60
#define REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB               0x70
#define REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB    0x80

/* Bind types & opcodes */
#define BIND_TYPE_POINTER                                   1
#define BIND_TYPE_TEXT_ABSOLUTE32                           2
#define BIND_TYPE_TEXT_PCREL32                              3

#define BIND_OPCODE_MASK                                    0xF0
#define BIND_IMMEDIATE_MASK                                 0x0F
#define BIND_OPCODE_DONE                                    0x00
#define BIND_OPCODE_SET_DYLIB_ORDINAL_IMM                   0x10
#define BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB                  0x20
#define BIND_OPCODE_SET_DYLIB_SPECIAL_IMM                   0x30
#define BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM           0x40
#define BIND_OPCODE_SET_TYPE_IMM                            0x50
#define BIND_OPCODE_SET_ADDEND_SLEB                         0x60
#define BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB             0x70
#define BIND_OPCODE_ADD_ADDR_ULEB                           0x80
#define BIND_OPCODE_DO_BIND                                 0x90
#define BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB                   0xA0
#define BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED             0xB0
#define BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB        0xC0

#define ALIGN_DOWN(x, a) ((x) & ~((a) - 1u))
#define ALIGN_UP(x, a)   (((x) + ((a) - 1u)) & ~((a) - 1u))

typedef struct {
    uint32_t magic;
    uint32_t nfat_arch;
} macho_fat_header_t;

typedef struct {
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t offset;
    uint32_t size;
    uint32_t align;
} macho_fat_arch_t;

typedef struct {
    uint32_t magic;
    int32_t  cputype;
    int32_t  cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
} macho_header_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
} macho_load_command_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
    char     segname[16];
    uint32_t vmaddr;
    uint32_t vmsize;
    uint32_t fileoff;
    uint32_t filesize;
    uint32_t maxprot;
    uint32_t initprot;
    uint32_t nsects;
    uint32_t flags;
} macho_segment_command_t;

typedef struct {
    char     sectname[16];
    char     segname[16];
    uint32_t addr;
    uint32_t size;
    uint32_t offset;
    uint32_t align;
    uint32_t reloff;
    uint32_t nreloc;
    uint32_t flags;
    uint32_t reserved1;
    uint32_t reserved2;
} macho_section_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t rebase_off;
    uint32_t rebase_size;
    uint32_t bind_off;
    uint32_t bind_size;
    uint32_t weak_bind_off;
    uint32_t weak_bind_size;
    uint32_t lazy_bind_off;
    uint32_t lazy_bind_size;
    uint32_t export_off;
    uint32_t export_size;
} macho_dyld_info_command_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
    uint64_t entryoff;
    uint64_t stacksize;
} macho_entry_point_command_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t cryptoff;
    uint32_t cryptsize;
    uint32_t cryptid;
} macho_encryption_info_command_t;

typedef struct {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t symoff;
    uint32_t nsyms;
    uint32_t stroff;
    uint32_t strsize;
} macho_symtab_command_t;

typedef struct {
    uint32_t n_strx;
    uint8_t  n_type;
    uint8_t  n_sect;
    int16_t  n_desc;
    uint32_t n_value;
} macho_nlist_32_t;

static inline uint32_t bswap32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8)  |
           ((v & 0x00FF0000u) >> 8)  |
           ((v & 0xFF000000u) >> 24);
}

/* --------------------------------------------------------------------------
 * Portable file reader (sceIo on Vita, stdio on host)
 * -------------------------------------------------------------------------- */
typedef struct {
#ifdef __vita__
    SceUID fd;
#else
    FILE  *fp;
#endif
} mfile_t;

static int mfile_open(mfile_t *mf, const char *path) {
#ifdef __vita__
    mf->fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    return (mf->fd >= 0) ? 0 : -1;
#else
    mf->fp = fopen(path, "rb");
    return mf->fp ? 0 : -1;
#endif
}

static void mfile_close(mfile_t *mf) {
#ifdef __vita__
    if (mf->fd >= 0) {
        sceIoClose(mf->fd);
        mf->fd = -1;
    }
#else
    if (mf->fp) {
        fclose(mf->fp);
        mf->fp = NULL;
    }
#endif
}

static int mfile_read_at(mfile_t *mf, uint32_t offset, void *dst, size_t len) {
    if (len == 0) return 0;
#ifdef __vita__
    if (sceIoLseek(mf->fd, (SceOff)offset, SCE_SEEK_SET) != (SceOff)offset) {
        return -1;
    }
    size_t got = 0;
    while (got < len) {
        size_t rem = len - got;
        SceSize chunk = (SceSize)(rem > (4u * 1024u * 1024u) ? (4u * 1024u * 1024u) : rem);
        int rd = sceIoRead(mf->fd, (uint8_t *)dst + got, chunk);
        if (rd <= 0) return -2;
        got += (size_t)rd;
    }
    return 0;
#else
    if (fseek(mf->fp, (long)offset, SEEK_SET) != 0) return -1;
    if (fread(dst, 1, len, mf->fp) != len) return -2;
    return 0;
#endif
}

/* --------------------------------------------------------------------------
 * ULEB128 / SLEB128 decoders
 * -------------------------------------------------------------------------- */
static uint64_t read_uleb128(const uint8_t **p, const uint8_t *end) {
    uint64_t result = 0;
    unsigned shift = 0;
    while (*p < end) {
        uint8_t byte = *(*p)++;
        result |= (uint64_t)(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) break;
        shift += 7;
    }
    return result;
}

static int64_t read_sleb128(const uint8_t **p, const uint8_t *end) {
    int64_t result = 0;
    unsigned shift = 0;
    uint8_t byte = 0;
    while (*p < end) {
        byte = *(*p)++;
        result |= (int64_t)(byte & 0x7Fu) << shift;
        shift += 7;
        if ((byte & 0x80u) == 0) break;
    }
    if ((shift < 64) && (byte & 0x40u)) {
        result |= -(1LL << shift);
    }
    return result;
}

/* --------------------------------------------------------------------------
 * Address translation helper (segment index + offset -> mapped pointer)
 * -------------------------------------------------------------------------- */
static uint8_t *seg_offset_to_ptr(const dust_macho_t *img,
                                  uint8_t seg_index,
                                  uint64_t seg_offset,
                                  uint32_t *out_vmaddr) {
    if (seg_index >= (uint8_t)img->num_segments) {
        dust_log("[macho] ERROR: invalid segment index %u (max %d)\n",
                 (unsigned)seg_index, img->num_segments);
        return NULL;
    }
    const dust_macho_segment_t *seg = &img->segments[seg_index];
    if (!seg->mapped) {
        dust_log("[macho] ERROR: relocation targets unmapped segment %u (%s)\n",
                 (unsigned)seg_index, seg->segname);
        return NULL;
    }
    if (seg_offset + 4u > seg->vmsize) {
        dust_log("[macho] ERROR: relocation offset 0x%llx out of bounds for %s (vmsize 0x%x)\n",
                 (unsigned long long)seg_offset, seg->segname, seg->vmsize);
        return NULL;
    }
    uint32_t vmaddr = seg->vmaddr + (uint32_t)seg_offset;
    if (out_vmaddr) *out_vmaddr = vmaddr;
    return (uint8_t *)((uintptr_t)img->base + (uintptr_t)(vmaddr - img->text_vmaddr));
}

/* --------------------------------------------------------------------------
 * LC_DYLD_INFO_ONLY: Rebase bytecode interpreter
 * -------------------------------------------------------------------------- */
static int apply_rebase_at(dust_macho_t *img, uint8_t type,
                           uint8_t seg_index, uint64_t seg_offset) {
    uint8_t *ptr = seg_offset_to_ptr(img, seg_index, seg_offset, NULL);
    if (!ptr) return -1;

    uint32_t slide32 = (uint32_t)img->slide;
    switch (type) {
        case REBASE_TYPE_POINTER:
        case REBASE_TYPE_TEXT_ABSOLUTE32: {
            uint32_t val;
            memcpy(&val, ptr, sizeof(val));
            val += slide32;
            memcpy(ptr, &val, sizeof(val));
            img->rebase_count++;
            return 0;
        }
        case REBASE_TYPE_TEXT_PCREL32:
            /* PC-relative offsets inside the contiguous image do not change with slide */
            img->rebase_count++;
            return 0;
        default:
            dust_log("[macho] ERROR: unknown rebase type %u\n", (unsigned)type);
            return -2;
    }
}

static int run_rebase_stream(dust_macho_t *img, const uint8_t *buf, size_t size) {
    const uint8_t *p = buf;
    const uint8_t *end = buf + size;

    uint8_t  type = 0;
    uint8_t  seg_index = 0;
    uint64_t seg_offset = 0;
    int      done = 0;

    while (!done && p < end) {
        uint8_t byte = *p++;
        uint8_t opcode = byte & REBASE_OPCODE_MASK;
        uint8_t imm = byte & REBASE_IMMEDIATE_MASK;

        switch (opcode) {
            case REBASE_OPCODE_DONE:
                done = 1;
                break;

            case REBASE_OPCODE_SET_TYPE_IMM:
                type = imm;
                break;

            case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
                seg_index = imm;
                seg_offset = read_uleb128(&p, end);
                break;

            case REBASE_OPCODE_ADD_ADDR_ULEB:
                seg_offset = (uint64_t)((uint32_t)(seg_offset + read_uleb128(&p, end)));
                break;

            case REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
                seg_offset += (uint64_t)imm * 4u;
                break;

            case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
                for (uint32_t i = 0; i < imm; i++) {
                    if (apply_rebase_at(img, type, seg_index, seg_offset) < 0) return -1;
                    seg_offset += 4u;
                }
                break;

            case REBASE_OPCODE_DO_REBASE_ULEB_TIMES: {
                uint64_t count = read_uleb128(&p, end);
                for (uint64_t i = 0; i < count; i++) {
                    if (apply_rebase_at(img, type, seg_index, seg_offset) < 0) return -1;
                    seg_offset += 4u;
                }
                break;
            }

            case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
                if (apply_rebase_at(img, type, seg_index, seg_offset) < 0) return -1;
                seg_offset = (uint64_t)((uint32_t)(seg_offset + 4u + read_uleb128(&p, end)));
                break;

            case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB: {
                uint64_t count = read_uleb128(&p, end);
                uint64_t skip  = read_uleb128(&p, end);
                for (uint64_t i = 0; i < count; i++) {
                    if (apply_rebase_at(img, type, seg_index, seg_offset) < 0) return -1;
                    seg_offset = (uint64_t)((uint32_t)(seg_offset + 4u + skip));
                }
                break;
            }

            default:
                dust_log("[macho] ERROR: unknown rebase opcode 0x%02x at offset %lu\n",
                         (unsigned)byte, (unsigned long)(p - buf - 1));
                return -2;
        }
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * LC_DYLD_INFO_ONLY: Bind & Lazy Bind bytecode interpreter
 * -------------------------------------------------------------------------- */
static int apply_bind_at(dust_macho_t *img, uint8_t type,
                         uint8_t seg_index, uint64_t seg_offset,
                         const char *sym_name, int64_t addend,
                         int is_lazy) {
    uint32_t target_vmaddr = 0;
    uint8_t *ptr = seg_offset_to_ptr(img, seg_index, seg_offset, &target_vmaddr);
    if (!ptr) return -1;

    int is_stub = 0;
    void *sym_addr = dust_resolver_lookup(sym_name, &is_stub);
    if (is_stub) {
        img->unresolved_bind_count++;
    }

    uint32_t val32 = 0;
    switch (type) {
        case BIND_TYPE_POINTER:
        case BIND_TYPE_TEXT_ABSOLUTE32:
            val32 = (uint32_t)((uintptr_t)sym_addr + (intptr_t)addend);
            memcpy(ptr, &val32, sizeof(val32));
            break;

        case BIND_TYPE_TEXT_PCREL32: {
            uintptr_t runtime_loc = (uintptr_t)ptr;
            val32 = (uint32_t)((uintptr_t)sym_addr + (intptr_t)addend - (runtime_loc + 4u));
            memcpy(ptr, &val32, sizeof(val32));
            break;
        }

        default:
            dust_log("[macho] ERROR: unknown bind type %u for symbol %s\n",
                     (unsigned)type, sym_name ? sym_name : "(null)");
            return -2;
    }

    if (is_lazy) {
        img->lazy_bind_count++;
    } else {
        img->bind_count++;
    }
    return 0;
}

static int run_bind_stream(dust_macho_t *img, const uint8_t *buf, size_t size, int is_lazy) {
    const uint8_t *p = buf;
    const uint8_t *end = buf + size;

    int32_t     dylib_ordinal = 0;
    const char *sym_name = NULL;
    uint8_t     sym_flags = 0;
    uint8_t     type = BIND_TYPE_POINTER; /* lazy_bind omits SET_TYPE_IMM, defaults to POINTER */
    int64_t     addend = 0;
    uint8_t     seg_index = 0;
    uint64_t    seg_offset = 0;
    int         done = 0;

    (void)dylib_ordinal;
    (void)sym_flags;

    while (!done && p < end) {
        uint8_t byte = *p++;
        uint8_t opcode = byte & BIND_OPCODE_MASK;
        uint8_t imm = byte & BIND_IMMEDIATE_MASK;

        switch (opcode) {
            case BIND_OPCODE_DONE:
                if (!is_lazy) {
                    done = 1;
                } else {
                    /* In lazy_bind, DONE terminates one entry; reset per-entry state and continue */
                    addend = 0;
                    type = BIND_TYPE_POINTER;
                }
                break;

            case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
                dylib_ordinal = (int32_t)imm;
                break;

            case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
                dylib_ordinal = (int32_t)read_uleb128(&p, end);
                break;

            case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
                if (imm == 0) {
                    dylib_ordinal = 0;
                } else {
                    int8_t sign_ext = (int8_t)(BIND_OPCODE_MASK | imm);
                    dylib_ordinal = (int32_t)sign_ext;
                }
                break;

            case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
                sym_flags = imm;
                sym_name = (const char *)p;
                while (p < end && *p != '\0') p++;
                if (p < end) p++; /* consume NUL */
                break;

            case BIND_OPCODE_SET_TYPE_IMM:
                type = imm;
                break;

            case BIND_OPCODE_SET_ADDEND_SLEB:
                addend = read_sleb128(&p, end);
                break;

            case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
                seg_index = imm;
                seg_offset = read_uleb128(&p, end);
                break;

            case BIND_OPCODE_ADD_ADDR_ULEB:
                seg_offset = (uint64_t)((uint32_t)(seg_offset + read_uleb128(&p, end)));
                break;

            case BIND_OPCODE_DO_BIND:
                if (apply_bind_at(img, type, seg_index, seg_offset, sym_name, addend, is_lazy) < 0)
                    return -1;
                seg_offset += 4u;
                break;

            case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
                if (apply_bind_at(img, type, seg_index, seg_offset, sym_name, addend, is_lazy) < 0)
                    return -1;
                seg_offset = (uint64_t)((uint32_t)(seg_offset + 4u + read_uleb128(&p, end)));
                break;

            case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
                if (apply_bind_at(img, type, seg_index, seg_offset, sym_name, addend, is_lazy) < 0)
                    return -1;
                seg_offset += 4u + (uint64_t)imm * 4u;
                break;

            case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB: {
                uint64_t count = read_uleb128(&p, end);
                uint64_t skip  = read_uleb128(&p, end);
                for (uint64_t i = 0; i < count; i++) {
                    if (apply_bind_at(img, type, seg_index, seg_offset, sym_name, addend, is_lazy) < 0)
                        return -1;
                    seg_offset = (uint64_t)((uint32_t)(seg_offset + 4u + skip));
                }
                break;
            }

            default:
                dust_log("[macho] ERROR: unknown %sbind opcode 0x%02x at offset %lu\n",
                         is_lazy ? "lazy_" : "", (unsigned)byte, (unsigned long)(p - buf - 1));
                return -2;
        }
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */
int dust_macho_load(const char *path, dust_macho_t *out_img) {
    if (!path || !out_img) return -1;
    memset(out_img, 0, sizeof(*out_img));
    out_img->memblock_id = -1;

    mfile_t mf;
    if (mfile_open(&mf, path) < 0) {
        dust_log("[macho] ERROR: cannot open %s\n", path);
        return -2;
    }

    /* 1. Detect thin vs fat Mach-O */
    uint32_t magic = 0;
    if (mfile_read_at(&mf, 0, &magic, sizeof(magic)) < 0) {
        dust_log("[macho] ERROR: failed to read magic from %s\n", path);
        mfile_close(&mf);
        return -3;
    }

    uint32_t slice_off = 0;
    uint32_t slice_sz = 0;

    if (magic == MACHO_FAT_CIGAM || magic == MACHO_FAT_MAGIC) {
        macho_fat_header_t fh;
        if (mfile_read_at(&mf, 0, &fh, sizeof(fh)) < 0) {
            mfile_close(&mf);
            return -4;
        }
        uint32_t narch = (magic == MACHO_FAT_CIGAM) ? bswap32(fh.nfat_arch) : fh.nfat_arch;
        if (narch == 0 || narch > 16) {
            dust_log("[macho] ERROR: invalid fat nfat_arch=%u\n", narch);
            mfile_close(&mf);
            return -5;
        }
        int found = 0;
        for (uint32_t i = 0; i < narch; i++) {
            macho_fat_arch_t fa;
            uint32_t off = (uint32_t)(sizeof(macho_fat_header_t) + i * sizeof(macho_fat_arch_t));
            if (mfile_read_at(&mf, off, &fa, sizeof(fa)) < 0) {
                mfile_close(&mf);
                return -6;
            }
            uint32_t cputype = (magic == MACHO_FAT_CIGAM) ? bswap32(fa.cputype) : fa.cputype;
            uint32_t foff    = (magic == MACHO_FAT_CIGAM) ? bswap32(fa.offset)  : fa.offset;
            uint32_t fsize   = (magic == MACHO_FAT_CIGAM) ? bswap32(fa.size)    : fa.size;
            if (cputype == (uint32_t)MACHO_CPU_TYPE_ARM) {
                slice_off = foff;
                slice_sz = fsize;
                found = 1;
                break;
            }
        }
        if (!found) {
            dust_log("[macho] ERROR: fat Mach-O has no ARMv7 (CPU_TYPE_ARM=12) slice\n");
            mfile_close(&mf);
            return -7;
        }
        dust_log("[macho] Fat Mach-O detected: selected ARMv7 slice @ offset=0x%x size=%u\n",
                 slice_off, slice_sz);
    }

    out_img->slice_offset = slice_off;
    out_img->slice_size = slice_sz;

    /* 2. Read 32-bit Mach-O header */
    macho_header_t mh;
    if (mfile_read_at(&mf, slice_off, &mh, sizeof(mh)) < 0) {
        mfile_close(&mf);
        return -8;
    }
    if (mh.magic != MACHO_MH_MAGIC || mh.cputype != MACHO_CPU_TYPE_ARM) {
        dust_log("[macho] ERROR: invalid Mach-O header magic=0x%08x cputype=%d\n",
                 mh.magic, mh.cputype);
        mfile_close(&mf);
        return -9;
    }

    /* 3. Read load commands buffer */
    uint8_t *cmds_buf = (uint8_t *)malloc(mh.sizeofcmds);
    if (!cmds_buf) {
        mfile_close(&mf);
        return -10;
    }
    if (mfile_read_at(&mf, slice_off + (uint32_t)sizeof(macho_header_t),
                      cmds_buf, mh.sizeofcmds) < 0) {
        free(cmds_buf);
        mfile_close(&mf);
        return -11;
    }

    uint32_t min_va = 0xFFFFFFFFu;
    uint32_t max_va = 0;
    uint32_t symtab_off = 0, symtab_nsyms = 0, symtab_stroff = 0, symtab_strsize = 0;

    const uint8_t *cursor = cmds_buf;
    const uint8_t *cmds_end = cmds_buf + mh.sizeofcmds;

    for (uint32_t i = 0; i < mh.ncmds; i++) {
        if (cursor + sizeof(macho_load_command_t) > cmds_end) break;
        const macho_load_command_t *lc = (const macho_load_command_t *)cursor;
        if (lc->cmdsize < sizeof(macho_load_command_t) || cursor + lc->cmdsize > cmds_end) {
            dust_log("[macho] ERROR: corrupt load command %u (cmdsize=%u)\n", i, lc->cmdsize);
            free(cmds_buf);
            mfile_close(&mf);
            return -12;
        }

        if (lc->cmd == MACHO_LC_SEGMENT) {
            const macho_segment_command_t *sc = (const macho_segment_command_t *)cursor;
            if (out_img->num_segments >= DUST_MACHO_MAX_SEGMENTS) {
                dust_log("[macho] ERROR: too many LC_SEGMENT commands\n");
                free(cmds_buf);
                mfile_close(&mf);
                return -13;
            }
            dust_macho_segment_t *seg = &out_img->segments[out_img->num_segments++];
            memcpy(seg->segname, sc->segname, 16);
            seg->segname[16] = '\0';
            seg->vmaddr   = sc->vmaddr;
            seg->vmsize   = sc->vmsize;
            seg->fileoff  = sc->fileoff;
            seg->filesize = sc->filesize;
            seg->maxprot  = sc->maxprot;
            seg->initprot = sc->initprot;
            seg->nsects   = sc->nsects;
            seg->flags    = sc->flags;

            int is_mappable = (sc->vmsize > 0) &&
                              (strcmp(seg->segname, "__PAGEZERO") != 0) &&
                              (strcmp(seg->segname, "__LINKEDIT") != 0);
            seg->mapped = is_mappable;

            if (is_mappable) {
                if (sc->vmaddr < min_va) min_va = sc->vmaddr;
                if (sc->vmaddr + sc->vmsize > max_va) max_va = sc->vmaddr + sc->vmsize;
            }
            if (strcmp(seg->segname, "__TEXT") == 0) {
                out_img->text_vmaddr = sc->vmaddr;
                out_img->text_vmsize = sc->vmsize;
            } else if (strcmp(seg->segname, "__DATA") == 0) {
                out_img->data_vmaddr = sc->vmaddr;
                out_img->data_vmsize = sc->vmsize;
            }

            /* Parse sections inside this segment */
            const macho_section_t *sects =
                (const macho_section_t *)(cursor + sizeof(macho_segment_command_t));
            for (uint32_t s = 0; s < sc->nsects; s++) {
                if (out_img->num_sections >= DUST_MACHO_MAX_SECTIONS) break;
                dust_macho_section_t *ds = &out_img->sections[out_img->num_sections++];
                memcpy(ds->sectname, sects[s].sectname, 16);
                ds->sectname[16] = '\0';
                memcpy(ds->segname, sects[s].segname, 16);
                ds->segname[16] = '\0';
                ds->addr   = sects[s].addr;
                ds->size   = sects[s].size;
                ds->offset = sects[s].offset;
                ds->flags  = sects[s].flags;
                ds->runtime_addr = NULL;
            }
        } else if (lc->cmd == MACHO_LC_DYLD_INFO_ONLY || lc->cmd == MACHO_LC_DYLD_INFO) {
            const macho_dyld_info_command_t *di = (const macho_dyld_info_command_t *)cursor;
            out_img->rebase_off     = di->rebase_off;
            out_img->rebase_size    = di->rebase_size;
            out_img->bind_off       = di->bind_off;
            out_img->bind_size      = di->bind_size;
            out_img->weak_bind_off  = di->weak_bind_off;
            out_img->weak_bind_size = di->weak_bind_size;
            out_img->lazy_bind_off  = di->lazy_bind_off;
            out_img->lazy_bind_size = di->lazy_bind_size;
        } else if (lc->cmd == MACHO_LC_SYMTAB) {
            const macho_symtab_command_t *st = (const macho_symtab_command_t *)cursor;
            symtab_off     = st->symoff;
            symtab_nsyms   = st->nsyms;
            symtab_stroff  = st->stroff;
            symtab_strsize = st->strsize;
        } else if (lc->cmd == MACHO_LC_MAIN) {
            const macho_entry_point_command_t *ep = (const macho_entry_point_command_t *)cursor;
            out_img->entryoff = (uint32_t)ep->entryoff;
        } else if (lc->cmd == MACHO_LC_ENCRYPTION) {
            const macho_encryption_info_command_t *enc =
                (const macho_encryption_info_command_t *)cursor;
            if (enc->cryptid != 0) {
                dust_log("[macho] ERROR: binary is FairPlay encrypted (cryptid=%u)\n", enc->cryptid);
                free(cmds_buf);
                mfile_close(&mf);
                return -14;
            }
        }

        cursor += lc->cmdsize;
    }

    free(cmds_buf);

    if (min_va >= max_va || out_img->text_vmsize == 0) {
        dust_log("[macho] ERROR: no mappable __TEXT/__DATA segments found\n");
        mfile_close(&mf);
        return -15;
    }

    size_t span = (size_t)(max_va - min_va);
#ifdef __vita__
    size_t alloc_size = ALIGN_UP(span, 0x100000u); /* 1 MB align for Vita memblock */
    SceUID mb = sceKernelAllocMemBlock("dust_macho",
                                       SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                       alloc_size, NULL);
    if (mb < 0) {
        SceKernelAllocMemBlockKernelOpt opt;
        memset(&opt, 0, sizeof(opt));
        opt.size = sizeof(opt);
        mb = kuKernelAllocMemBlock("dust_macho",
                                   SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                   alloc_size, &opt);
    }
    if (mb < 0) {
        dust_log("[macho] ERROR: failed to allocate %lu bytes RWX block (0x%08x)\n",
                 (unsigned long)alloc_size, (unsigned)mb);
        mfile_close(&mf);
        return -16;
    }

    void *base = NULL;
    if (sceKernelGetMemBlockBase(mb, &base) < 0 || !base) {
        sceKernelFreeMemBlock(mb);
        mfile_close(&mf);
        return -17;
    }

    int prc = kuKernelMemProtect(base, alloc_size,
                                 KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE | KU_KERNEL_PROT_EXEC);
    if (prc < 0) {
        dust_log("[macho] ERROR: kuKernelMemProtect RWX failed (0x%08x)\n", (unsigned)prc);
        sceKernelFreeMemBlock(mb);
        mfile_close(&mf);
        return -18;
    }
    out_img->memblock_id = mb;
#else
    size_t alloc_size = ALIGN_UP(span, 0x1000u);
    void *base = NULL;
    if (posix_memalign(&base, 4096, alloc_size) != 0 || !base) {
        mfile_close(&mf);
        return -16;
    }
#endif

    /* Zero-fill entire block (covers __bss and __common) */
    memset(base, 0, alloc_size);

    out_img->base = base;
    out_img->alloc_size = alloc_size;
    out_img->slide = (uintptr_t)base - (uintptr_t)min_va;

    /* 4. Copy mapped segment data into contiguous RWX block */
    for (int i = 0; i < out_img->num_segments; i++) {
        const dust_macho_segment_t *seg = &out_img->segments[i];
        if (!seg->mapped || seg->filesize == 0) continue;

        uint8_t *dst = (uint8_t *)base + (seg->vmaddr - min_va);
        if (mfile_read_at(&mf, slice_off + seg->fileoff, dst, seg->filesize) < 0) {
            dust_log("[macho] ERROR: failed to read segment %s (%u bytes)\n",
                     seg->segname, seg->filesize);
            mfile_close(&mf);
            dust_macho_unload(out_img);
            return -19;
        }
        dust_log("[macho] Mapped %s: vm=0x%08x..0x%08x file=%u B -> %p\n",
                 seg->segname, seg->vmaddr, seg->vmaddr + seg->vmsize,
                 seg->filesize, (void *)dst);
    }

    /* Populate runtime addresses for sections in mapped segments */
    for (int s = 0; s < out_img->num_sections; s++) {
        dust_macho_section_t *ds = &out_img->sections[s];
        if (ds->addr >= min_va && ds->addr < max_va) {
            ds->runtime_addr = (void *)((uintptr_t)base + (uintptr_t)(ds->addr - min_va));
        }
    }

    if (out_img->entryoff != 0) {
        out_img->entry_addr =
            (void *)((uintptr_t)base + (uintptr_t)(out_img->text_vmaddr - min_va) + out_img->entryoff);
    }

    /* 5. Execute LC_DYLD_INFO_ONLY rebase, bind, weak_bind, and eager lazy_bind */
    if (out_img->rebase_size > 0) {
        uint8_t *buf = (uint8_t *)malloc(out_img->rebase_size);
        if (!buf || mfile_read_at(&mf, slice_off + out_img->rebase_off, buf, out_img->rebase_size) < 0) {
            free(buf);
            mfile_close(&mf);
            dust_macho_unload(out_img);
            return -20;
        }
        int rc = run_rebase_stream(out_img, buf, out_img->rebase_size);
        free(buf);
        if (rc < 0) {
            mfile_close(&mf);
            dust_macho_unload(out_img);
            return -21;
        }
    }

    if (out_img->bind_size > 0) {
        uint8_t *buf = (uint8_t *)malloc(out_img->bind_size);
        if (!buf || mfile_read_at(&mf, slice_off + out_img->bind_off, buf, out_img->bind_size) < 0) {
            free(buf);
            mfile_close(&mf);
            dust_macho_unload(out_img);
            return -22;
        }
        int rc = run_bind_stream(out_img, buf, out_img->bind_size, 0);
        free(buf);
        if (rc < 0) {
            mfile_close(&mf);
            dust_macho_unload(out_img);
            return -23;
        }
    }

    if (out_img->weak_bind_size > 0) {
        uint8_t *buf = (uint8_t *)malloc(out_img->weak_bind_size);
        if (!buf || mfile_read_at(&mf, slice_off + out_img->weak_bind_off, buf, out_img->weak_bind_size) < 0) {
            free(buf);
            mfile_close(&mf);
            dust_macho_unload(out_img);
            return -24;
        }
        int rc = run_bind_stream(out_img, buf, out_img->weak_bind_size, 0);
        free(buf);
        if (rc < 0) {
            mfile_close(&mf);
            dust_macho_unload(out_img);
            return -25;
        }
    }

    if (out_img->lazy_bind_size > 0) {
        uint8_t *buf = (uint8_t *)malloc(out_img->lazy_bind_size);
        if (!buf || mfile_read_at(&mf, slice_off + out_img->lazy_bind_off, buf, out_img->lazy_bind_size) < 0) {
            free(buf);
            mfile_close(&mf);
            dust_macho_unload(out_img);
            return -26;
        }
        int rc = run_bind_stream(out_img, buf, out_img->lazy_bind_size, 1);
        free(buf);
        if (rc < 0) {
            mfile_close(&mf);
            dust_macho_unload(out_img);
            return -27;
        }
    }

    /* 5b. Register external defined Mach-O exports (e.g. _xamarin_get_block_descriptor) for dlsym() */
    if (symtab_nsyms > 0 && symtab_strsize > 0 && symtab_nsyms < 200000u && symtab_strsize < 8u * 1024u * 1024u) {
        size_t syms_bytes = (size_t)symtab_nsyms * sizeof(macho_nlist_32_t);
        macho_nlist_32_t *syms = (macho_nlist_32_t *)malloc(syms_bytes);
        char *strs = (char *)malloc(symtab_strsize + 1u);
        if (syms && strs &&
            mfile_read_at(&mf, slice_off + symtab_off, syms, syms_bytes) == 0 &&
            mfile_read_at(&mf, slice_off + symtab_stroff, strs, symtab_strsize) == 0) {
            strs[symtab_strsize] = '\0';
            uint32_t exported = 0;
            for (uint32_t i = 0; i < symtab_nsyms; i++) {
                uint8_t ntype = syms[i].n_type;
                /* Non-stab, N_SECT (0x0e), N_EXT (0x01) */
                if ((ntype & 0xe0u) == 0 && (ntype & 0x0fu) == 0x0fu &&
                    syms[i].n_value >= min_va && syms[i].n_value < max_va &&
                    syms[i].n_strx > 0 && syms[i].n_strx < symtab_strsize) {
                    const char *sname = strs + syms[i].n_strx;
                    if (sname[0] != '\0') {
                        uintptr_t raddr = (uintptr_t)out_img->base + (uintptr_t)(syms[i].n_value - min_va);
                        if (syms[i].n_desc & 0x0008 /* N_ARM_THUMB_DEF */) raddr |= 1u;
                        char *copy = strdup(sname);
                        if (copy) {
                            dust_resolver_register(copy, (void *)raddr);
                            exported++;
                        }
                    }
                }
            }
            if (exported > 0) {
                dust_log("[macho] Registered %u Mach-O exported symbols for dlsym\n", exported);
            }
        }
        free(syms);
        free(strs);
    }

    mfile_close(&mf);

    /* Count __DATA,__mod_init_func entries */
    void *init_addr = NULL;
    uint32_t init_sz = 0;
    if (dust_macho_get_section(out_img, "__DATA", "__mod_init_func", &init_addr, &init_sz) == 0) {
        out_img->mod_init_count = init_sz / 4u;
    }

    /* 5c. Upgrade deprecated ARMv6 CP15DMB (`mcr p15, #0, rX, c7, c10, #5`, 0xee07?fba)
     *     in __TEXT,__text to native ARMv7 `dmb ish` (0xf57ff05b). Semantically identical
     *     on PS Vita Cortex-A9 and required for Vita3K Dynarmic compatibility. */
    {
        void *txt_addr = NULL;
        uint32_t txt_sz = 0;
        if (dust_macho_get_section(out_img, "__TEXT", "__text", &txt_addr, &txt_sz) == 0 &&
            txt_addr && txt_sz >= 4u) {
            uint32_t *insns = (uint32_t *)txt_addr;
            uint32_t nwords = txt_sz / 4u;
            uint32_t patched = 0;
            for (uint32_t i = 0; i < nwords; i++) {
                if ((insns[i] & 0xFFFF0FFFu) == 0xEE070FBAu) {
                    insns[i] = 0xF57FF05Bu; /* dmb ish */
                    patched++;
                }
            }
            if (patched > 0) {
                dust_log("[macho] Upgraded %u legacy CP15DMB instructions to ARMv7 dmb ish\n", patched);
            }

            /* 5d. Rewrite Mono AOT implicit null checks (`ldrb lr, [rX]`, 0xe5dXe000) to
             *     explicit null-check stubs calling Mono's `_throw_corlib_exception(0xdb, ip)`.
             *     iOS relies on Mach EXC_BAD_ACCESS / SIGSEGV to turn a NULL deref at
             *     `ldrb lr, [rX]` into managed System.NullReferenceException (which Dust
             *     intentionally catches around optional ambience/audio cues). PS Vita
             *     usermode cannot catch Data Aborts, so we emit 13 tiny 5-instruction stubs
             *     (r0..r12) in __TEXT tail padding and branch to them with `bl`. */
            uint32_t txt_vm = (uint32_t)((uintptr_t)txt_addr - out_img->slide);
            uint32_t throw_vm = 0;
            for (uint32_t i = 0; i + 7u <= nwords; i++) {
                if (insns[i + 0] == 0xE1A0C00Du && /* mov r12, sp */
                    insns[i + 1] == 0xE92D5FF0u && /* push {r4-r11, r12, lr} */
                    insns[i + 2] == 0xE24DD080u && /* sub sp, sp, #128 */
                    insns[i + 3] == 0xEC8D0B20u && /* vstmia sp, {d0-d15} */
                    insns[i + 4] == 0xE24DD008u && /* sub sp, sp, #8 */
                    insns[i + 5] == 0xE28D20B0u && /* add r2, sp, #176 */
                    insns[i + 6] == 0xE28D3088u) { /* add r3, sp, #136 */
                    throw_vm = txt_vm + i * 4u;
                    break;
                }
            }

            uint32_t text_end_vm = out_img->text_vmaddr + out_img->text_vmsize;
            uint32_t max_sect_end = out_img->text_vmaddr;
            for (int s = 0; s < out_img->num_sections; s++) {
                const dust_macho_section_t *ds = &out_img->sections[s];
                if (strcmp(ds->segname, "__TEXT") == 0) {
                    uint32_t se = ds->addr + ds->size;
                    if (se > max_sect_end) max_sect_end = se;
                }
            }
            uint32_t stub_base_vm = ALIGN_UP(max_sect_end, 16u);
            const uint32_t k_num_regs = 13u; /* r0..r12 */
            const uint32_t k_stub_bytes = 20u; /* 5 ARM words per stub */

            if (throw_vm != 0 && stub_base_vm + k_num_regs * k_stub_bytes <= text_end_vm) {
                uint32_t *stub_ptr = (uint32_t *)((uintptr_t)out_img->base +
                                                  (uintptr_t)(stub_base_vm - min_va));
                for (uint32_t reg = 0; reg < k_num_regs; reg++) {
                    uint32_t svm = stub_base_vm + reg * k_stub_bytes;
                    int32_t b_off = (int32_t)throw_vm - (int32_t)(svm + 16u + 8u);
                    uint32_t *st = stub_ptr + reg * 5u;
                    st[0] = 0xE3500A01u | (reg << 16); /* cmp  r<reg>, #0x1000 */
                    st[1] = 0x212FFF1Eu;               /* bxhs lr              */
                    st[2] = 0xE1A0100Eu;               /* mov  r1, lr          */
                    st[3] = 0xE3A000DBu;               /* mov  r0, #0xdb (NullReferenceException) */
                    st[4] = 0xEA000000u | (((uint32_t)(b_off >> 2)) & 0x00FFFFFFu); /* b _throw_corlib_exception */
                }

                uint32_t null_patched = 0;
                for (uint32_t i = 0; i < nwords; i++) {
                    uint32_t w = insns[i];
                    if ((w & 0xFFF0FFFFu) != 0xE5D0E000u) continue;
                    /* Skip literal pools (Mono emits `b +8` == 0xea000000 right before inline words) */
                    if (i > 0 && insns[i - 1] == 0xEA000000u) continue;
                    uint32_t reg = (w >> 16) & 0xFu;
                    if (reg >= k_num_regs) continue;
                    uint32_t insn_vm = txt_vm + i * 4u;
                    if (insn_vm < 0x00010000u || insn_vm >= 0x00B50000u) continue;
                    uint32_t target_vm = stub_base_vm + reg * k_stub_bytes;
                    int32_t bl_off = (int32_t)target_vm - (int32_t)(insn_vm + 8u);
                    if (bl_off < -33554432 || bl_off > 33554428) continue;
                    insns[i] = 0xEB000000u | (((uint32_t)(bl_off >> 2)) & 0x00FFFFFFu);
                    null_patched++;
                }

                /* 5e. Also rewrite Mono AOT virtual-call implicit null checks:
                 *       ldr r<rt>, [r<rn>, #0]   ; 0xE59<rn><rt>000 (vtable load; folds null check)
                 *       mov lr, pc               ; 0xE1A0E00F (immediately overwrites lr!)
                 *       ldr pc, [r<rt>, #imm]    ; 0xE59<rt>F<imm> (virtual call)
                 *     Mono folds the null check into the vtable load and relies on SIGSEGV ->
                 *     NullReferenceException (e.g. Dust's QuestManager.UpdateQuestThread retry loop).
                 *     Since `mov lr, pc` immediately clobbers lr and a call clobbers CPSR, replacing
                 *     `ldr rt, [rn]` with a 6-word stub (`cmp rn,#0x1000; ldrhs rt,[rn]; bxhs lr;
                 *     mov r1,lr; mov r0,#0xdb; b _throw_corlib_exception`) is 100% ABI-safe. */
                uint32_t vstub_cur_vm = ALIGN_UP(stub_base_vm + k_num_regs * k_stub_bytes, 16u);
                const uint32_t k_vstub_bytes = 24u; /* 6 ARM words per (rt, rn) stub */
                uint32_t vstub_vm[13][13];
                memset(vstub_vm, 0, sizeof(vstub_vm));
                uint32_t vnull_patched = 0;
                uint32_t vstub_count = 0;

                for (uint32_t i = 0; i + 2u < nwords; i++) {
                    if (insns[i + 1u] != 0xE1A0E00Fu) continue; /* mov lr, pc */
                    uint32_t w0 = insns[i];
                    if ((w0 & 0xFFF00FFFu) != 0xE5900000u) continue; /* ldr rt, [rn, #0] */
                    if (i > 0 && insns[i - 1u] == 0xEA000000u) continue;
                    uint32_t rn = (w0 >> 16) & 0xFu;
                    uint32_t rt = (w0 >> 12) & 0xFu;
                    if (rn >= k_num_regs || rt >= k_num_regs) continue;
                    uint32_t w2 = insns[i + 2u];
                    if ((w2 & 0xFFFFF000u) != (0xE590F000u | (rt << 16))) continue; /* ldr pc, [rt, #imm] */
                    uint32_t insn_vm = txt_vm + i * 4u;
                    if (insn_vm < 0x00010000u || insn_vm >= 0x00B50000u) continue;

                    uint32_t target_vm = vstub_vm[rt][rn];
                    if (target_vm == 0) {
                        if (vstub_cur_vm + k_vstub_bytes > text_end_vm) continue;
                        target_vm = vstub_cur_vm;
                        vstub_cur_vm += k_vstub_bytes;
                        vstub_vm[rt][rn] = target_vm;
                        vstub_count++;

                        uint32_t *vst = (uint32_t *)((uintptr_t)out_img->base +
                                                     (uintptr_t)(target_vm - min_va));
                        int32_t b_off = (int32_t)throw_vm - (int32_t)(target_vm + 20u + 8u);
                        vst[0] = 0xE3500A01u | (rn << 16);                /* cmp   r<rn>, #0x1000 */
                        vst[1] = 0x25900000u | (rn << 16) | (rt << 12);   /* ldrhs r<rt>, [r<rn>] */
                        vst[2] = 0x212FFF1Eu;                             /* bxhs  lr             */
                        vst[3] = 0xE1A0100Eu;                             /* mov   r1, lr         */
                        vst[4] = 0xE3A000DBu;                             /* mov   r0, #0xdb      */
                        vst[5] = 0xEA000000u | (((uint32_t)(b_off >> 2)) & 0x00FFFFFFu); /* b _throw_corlib_exception */
                    }

                    int32_t bl_off = (int32_t)target_vm - (int32_t)(insn_vm + 8u);
                    if (bl_off < -33554432 || bl_off > 33554428) continue;
                    insns[i] = 0xEB000000u | (((uint32_t)(bl_off >> 2)) & 0x00FFFFFFu);
                    vnull_patched++;
                }

                dust_log("[macho] Rewrote %u Mono implicit null-checks + %u vtable null-checks (%u stubs) @ 0x%08x (throw=0x%08x)\n",
                         null_patched, vnull_patched, vstub_count, stub_base_vm, throw_vm);
            } else {
                dust_log("[macho] WARN: skipped implicit null-check rewrite (throw=0x%08x stub=0x%08x end=0x%08x)\n",
                         throw_vm, stub_base_vm, text_end_vm);
            }

            /* 5f. Raise Dust.Game1..cctor iPad base resScale from 0.8f (0.8*0.75=0.6 -> 432p)
             *     to 8/9 = 0.8888889f (0.8888889*0.75 = 2/3 -> exact 848x480 mainTarget matching
             *     UIScreen.bounds 848x480 with finalScale == 1.0 and zero clipping). */
            if (0x0006bdccu >= txt_vm && (0x0006bdccu - txt_vm) / 4u + 1u < nwords) {
                uint32_t idx = (0x0006bdccu - txt_vm) / 4u;
                if (idx > 0 && insns[idx - 1u] == 0xEA000000u &&
                    insns[idx] == 0x3F4CCCCDu && insns[idx + 1u] == 0xEEB72AC2u) {
                    insns[idx] = 0x3F638E39u; /* 8.0f / 9.0f -> 0.6666667f * 720 = 480p (848x480) */
                    dust_log("[macho] Patched Game1 resScale literal @ 0x0006bdcc: 0.8f -> 0.8888889f (848x480)\n");
                }
            }
        }
    }

    /* 6. Tighten segment permissions (__TEXT -> RX, __DATA -> RW) and flush I/D caches */
#ifdef __vita__
    for (int i = 0; i < out_img->num_segments; i++) {
        const dust_macho_segment_t *seg = &out_img->segments[i];
        if (!seg->mapped || seg->vmsize == 0) continue;
        void *seg_addr = (uint8_t *)out_img->base + (seg->vmaddr - min_va);
        size_t seg_len = ALIGN_UP(seg->vmsize, 0x1000u);
        if (strcmp(seg->segname, "__TEXT") == 0) {
            if (kuKernelMemProtect(seg_addr, seg_len, KU_KERNEL_PROT_READ | KU_KERNEL_PROT_EXEC) < 0) {
                dust_log("[macho] WARN: __TEXT RX tighten skipped (keeping RWX)\n");
            }
        } else if (strcmp(seg->segname, "__DATA") == 0) {
            if (kuKernelMemProtect(seg_addr, seg_len, KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE) < 0) {
                dust_log("[macho] WARN: __DATA RW tighten skipped (keeping RWX)\n");
            }
        }
    }
    kuKernelFlushCaches(out_img->base, out_img->alloc_size);
#endif
    dust_resolver_flush_stubs();

    dust_log("[macho] Loaded OK: base=%p slide=0x%lx entry=%p "
             "(rebase=%u, bind=%u, lazy=%u, unresolved=%u, mod_init=%u)\n",
             out_img->base,
             (unsigned long)out_img->slide,
             out_img->entry_addr,
             out_img->rebase_count,
             out_img->bind_count,
             out_img->lazy_bind_count,
             out_img->unresolved_bind_count,
             out_img->mod_init_count);
    return 0;
}

int dust_macho_get_section(const dust_macho_t *img,
                           const char *segname,
                           const char *sectname,
                           void **addr_out,
                           uint32_t *size_out) {
    if (!img || !segname || !sectname) return -1;
    for (int i = 0; i < img->num_sections; i++) {
        const dust_macho_section_t *s = &img->sections[i];
        if (strcmp(s->segname, segname) == 0 && strcmp(s->sectname, sectname) == 0) {
            if (addr_out) *addr_out = s->runtime_addr;
            if (size_out) *size_out = s->size;
            return 0;
        }
    }
    return -1;
}

int dust_macho_run_initializers(const dust_macho_t *img) {
    if (!img) return -1;
    void *addr = NULL;
    uint32_t size = 0;
    if (dust_macho_get_section(img, "__DATA", "__mod_init_func", &addr, &size) < 0 || !addr) {
        return 0;
    }

    uint32_t count = size / 4u;
    const uint32_t *ptrs = (const uint32_t *)addr;
    dust_log("[macho] Running %u __mod_init_func initializers...\n", count);

#ifdef __vita__
    for (uint32_t i = 0; i < count; i++) {
        typedef void (*init_fn_t)(void);
        init_fn_t fn = (init_fn_t)(uintptr_t)ptrs[i];
        if (fn) {
            dust_log("[macho]   mod_init[%u] @ %p\n", i, (void *)fn);
            dust_call_darwin_void(fn);
        }
    }
#else
    (void)ptrs;
#endif
    return (int)count;
}

void dust_macho_unload(dust_macho_t *img) {
    if (!img) return;
#ifdef __vita__
    if (img->memblock_id >= 0) {
        sceKernelFreeMemBlock(img->memblock_id);
        img->memblock_id = -1;
    }
#else
    free(img->base);
#endif
    img->base = NULL;
    img->alloc_size = 0;
}
