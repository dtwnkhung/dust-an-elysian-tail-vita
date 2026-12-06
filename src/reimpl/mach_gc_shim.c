#include "reimpl/mach_gc_shim.h"
#include "reimpl/logger.h"
#include "reimpl/mem_profiler.h"
#include "loader/abi_bridge.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#include <kubridge.h>
#else
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

/* --------------------------------------------------------------------------
 * Locking helper
 * -------------------------------------------------------------------------- */
#ifdef __vita__
static SceKernelLwMutexWork g_mach_mtx;
static int g_mach_mtx_init = 0;

static void mach_lock(void) {
    if (g_mach_mtx_init) sceKernelLockLwMutex(&g_mach_mtx, 1, NULL);
}
static void mach_unlock(void) {
    if (g_mach_mtx_init) sceKernelUnlockLwMutex(&g_mach_mtx, 1);
}
#else
static pthread_mutex_t g_mach_mtx = PTHREAD_MUTEX_INITIALIZER;
static void mach_lock(void) { pthread_mutex_lock(&g_mach_mtx); }
static void mach_unlock(void) { pthread_mutex_unlock(&g_mach_mtx); }
#endif

/* --------------------------------------------------------------------------
 * Single-Arena 16 KB-Unit Bitmap Allocator (vm_allocate / vm_deallocate /
 * vm_remap / mmap / munmap)
 *
 * Uses 16 KB bitmap granularity (matching Apple ARMv7/Mono AOT 16 KB
 * trampoline page pairs: vm_allocate(32 KB) -> vm_deallocate(+16 KB, 16 KB)
 * -> vm_remap(FIXED at +16 KB, 16 KB)) while preserving strict 64 KB
 * alignment for anonymous mmap / vm_allocate (required by Mono SGen GC).
 * Eliminates per-allocation SceKernelMemBlock padding waste, removes the
 * 128-block kernel table cap, supports exact 16 KB partial unmap & fixed
 * remap with ARM I/D cache flush, and supports file-backed mmap(fd >= 0).
 * -------------------------------------------------------------------------- */
#define DUST_VM_UNIT_SIZE      (16u * 1024u)
#define DUST_VM_ALIGN_SIZE     (64u * 1024u)
#define DUST_VM_ALIGN_UNITS    (DUST_VM_ALIGN_SIZE / DUST_VM_UNIT_SIZE) /* 4 */
#define DUST_VM_ARENA_UNITS    13824u /* 13824 * 16 KB = 216 MB contiguous arena */
#define DUST_VM_BMP_WORDS      (DUST_VM_ARENA_UNITS / 64u)
#define DUST_VM_MAX_FALLBACK   32u
#define ALIGN_UP_SZ(x, a)      (((size_t)(x) + ((size_t)(a) - 1u)) & ~((size_t)(a) - 1u))
#define ALIGN_UP_PTR(x, a)     (((uintptr_t)(x) + ((uintptr_t)(a) - 1u)) & ~((uintptr_t)(a) - 1u))

typedef struct {
    int       in_use;
#ifdef __vita__
    SceUID    uid;
#endif
    void     *raw_base;
    size_t    raw_size;
    uintptr_t base;      /* 64 KB aligned */
    size_t    size;      /* 16 KB aligned */
} dust_vm_block_t;

#ifdef __vita__
static SceUID          g_arena_uid      = -1;
#endif
static void           *g_arena_raw      = NULL;
static uintptr_t       g_arena_base     = 0;
static uint32_t        g_arena_units    = 0;
static uint64_t        g_arena_bmp[DUST_VM_BMP_WORDS];
static uint32_t        g_arena_hint     = 0;
static uint32_t        g_arena_used_u   = 0;
static uint32_t        g_arena_peak_u   = 0;
static int             g_arena_inited   = 0;

static dust_vm_block_t g_vm_fallback[DUST_VM_MAX_FALLBACK];
static uint64_t        g_fb_used_bytes  = 0;
static uint32_t        g_fb_used_blocks = 0;

static void vm_report_metrics_locked(void) {
    dust_mem_report_gc_arena(
        (uint64_t)g_arena_units * DUST_VM_UNIT_SIZE,
        (uint64_t)g_arena_used_u * DUST_VM_UNIT_SIZE,
        (uint64_t)g_arena_peak_u * DUST_VM_UNIT_SIZE,
        g_fb_used_bytes,
        g_fb_used_blocks
    );
}

static inline int bmp_test(uint32_t u) {
    return (int)((g_arena_bmp[u >> 6] >> (u & 63u)) & 1ULL);
}

static inline void bmp_set(uint32_t u) {
    g_arena_bmp[u >> 6] |= (1ULL << (u & 63u));
}

static inline void bmp_clear(uint32_t u) {
    g_arena_bmp[u >> 6] &= ~(1ULL << (u & 63u));
}

static void vm_arena_init_locked(void) {
    if (g_arena_inited) return;
    g_arena_inited = 1;
    memset(g_arena_bmp, 0, sizeof(g_arena_bmp));
    g_arena_hint = 0;
    g_arena_used_u = 0;
    g_arena_peak_u = 0;

    size_t want_bytes = (size_t)DUST_VM_ARENA_UNITS * DUST_VM_UNIT_SIZE;
#ifdef __vita__
    /* Allocate up to 128 MB + 64 KB once via SceKernelMemBlock so base is strictly
     * 64 KB-aligned AND executable (Mono AOT maps trampoline code pages via vm_remap/mmap). */
    static const size_t kArenaTiers[] = {
        216u * 1024u * 1024u,
        208u * 1024u * 1024u,
        192u * 1024u * 1024u,
        160u * 1024u * 1024u,
        128u * 1024u * 1024u,
        96u  * 1024u * 1024u,
        64u  * 1024u * 1024u,
    };
    size_t raw_sz = 0;
    SceUID uid = -1;
    for (size_t t = 0; t < sizeof(kArenaTiers) / sizeof(kArenaTiers[0]); t++) {
        if (kArenaTiers[t] > want_bytes) continue;
        size_t try_bytes = kArenaTiers[t];
        size_t try_raw = ALIGN_UP_SZ(try_bytes + DUST_VM_ALIGN_SIZE, 0x100000u);
        uid = sceKernelAllocMemBlock("dust_gc_arena",
                                     SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                     (SceSize)try_raw, NULL);
        if (uid >= 0) {
            want_bytes = try_bytes;
            raw_sz = try_raw;
            break;
        }
    }
    if (uid >= 0) {
        void *raw = NULL;
        if (sceKernelGetMemBlockBase(uid, &raw) >= 0 && raw) {
            int prc = kuKernelMemProtect(raw, raw_sz,
                                         KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE | KU_KERNEL_PROT_EXEC);
            if (prc < 0) {
                DUST_LOGW("GC arena kuKernelMemProtect RWX failed: 0x%08x", (unsigned)prc);
            }
            g_arena_uid   = uid;
            g_arena_raw   = raw;
            g_arena_base  = ALIGN_UP_PTR(raw, DUST_VM_ALIGN_SIZE);
            g_arena_units = (uint32_t)(want_bytes / DUST_VM_UNIT_SIZE);
            DUST_LOGI("GC single-arena ready (RWX): %u MB (%u x 16 KB units, 64 KB align) @ 0x%08x",
                      (unsigned)(want_bytes / (1024u * 1024u)),
                      g_arena_units, (unsigned)g_arena_base);
        } else {
            sceKernelFreeMemBlock(uid);
        }
    } else {
        DUST_LOGW("GC single-arena alloc failed (0x%08x); using fallback memblocks", (unsigned)uid);
    }
#else
    void *raw = NULL;
    if (posix_memalign(&raw, DUST_VM_ALIGN_SIZE, want_bytes) == 0 && raw) {
        g_arena_raw   = raw;
        g_arena_base  = (uintptr_t)raw;
        g_arena_units = DUST_VM_ARENA_UNITS;
    }
#endif
    vm_report_metrics_locked();
}

static int arena_find_run_locked(uint32_t need_units, uint32_t align_units,
                                 uint32_t start_u, uint32_t end_u) {
    if (align_units == 0) align_units = 1;
    uint32_t p = (start_u + align_units - 1u) & ~(align_units - 1u);
    while (p + need_units <= end_u) {
        uint32_t k = 0;
        for (; k < need_units; k++) {
            if (bmp_test(p + k)) break;
        }
        if (k == need_units) return (int)p;
        /* Skip past the busy unit, rounding up to next alignment boundary */
        p = ((p + k + 1u) + align_units - 1u) & ~(align_units - 1u);
    }
    return -1;
}

static int arena_find_run_topdown_locked(uint32_t need_units, uint32_t align_units,
                                         uint32_t end_u) {
    if (align_units == 0) align_units = 1;
    if (need_units > end_u) return -1;
    uint32_t max_start = (end_u - need_units) & ~(align_units - 1u);
    int32_t p = (int32_t)max_start;
    while (p >= 0) {
        int32_t bad = -1;
        for (int32_t k = (int32_t)need_units - 1; k >= 0; k--) {
            if (bmp_test((uint32_t)(p + k))) {
                bad = k;
                break;
            }
        }
        if (bad < 0) return (int)p;
        /* Jump strictly below the busy unit so the new window ends before p + bad */
        int32_t next_end = p + bad;
        if (next_end < (int32_t)need_units) break;
        p = (int32_t)(((uint32_t)(next_end - (int32_t)need_units)) & ~(align_units - 1u));
    }
    return -1;
}

static void *vm_alloc_aligned_ex(size_t size, size_t align_bytes) {
    if (size == 0) size = DUST_VM_UNIT_SIZE;
    size_t aligned_sz = ALIGN_UP_SZ(size, DUST_VM_UNIT_SIZE);
    uint32_t need_units = (uint32_t)(aligned_sz / DUST_VM_UNIT_SIZE);
    uint32_t align_units = (align_bytes >= DUST_VM_ALIGN_SIZE) ? DUST_VM_ALIGN_UNITS : 1u;

    mach_lock();
    if (!g_arena_inited) vm_arena_init_locked();

    /* Fast path: segregated two-ended allocation inside the 216 MB contiguous bitmap arena:
     * - Giant temporary LOS allocations (>= 8 MB, e.g. 10-16 MB XNB textures & 16-32 MB
     *   MSADPCM_TO_PCM MemoryStream buffers) allocate TOP-DOWN from the upper end so they
     *   coalesce cleanly when freed and never punch holes in the small/medium heap.
     * - Small/medium persistent allocations (< 8 MB, including SGen 128 KB sections, 1-4 MB
     *   nursery/major blocks, trampolines, metadata) allocate FIRST-FIT from unit 0 so they
     *   pack tightly at the low end [0..~115 MB), leaving ~100 MB contiguous at the top! */
    if (g_arena_base && need_units <= g_arena_units) {
        int start = -1;
        if (aligned_sz >= 8u * 1024u * 1024u) {
            start = arena_find_run_topdown_locked(need_units, align_units, g_arena_units);
        } else {
            start = arena_find_run_locked(need_units, align_units, 0, g_arena_units);
        }
        if (start >= 0) {
            for (uint32_t i = 0; i < need_units; i++) {
                bmp_set((uint32_t)start + i);
            }
            if (aligned_sz < 8u * 1024u * 1024u) {
                g_arena_hint = ((uint32_t)start + need_units) % g_arena_units;
            }
            g_arena_used_u += need_units;
            if (g_arena_used_u > g_arena_peak_u) g_arena_peak_u = g_arena_used_u;
            vm_report_metrics_locked();

            void *ret = (void *)(g_arena_base + (uintptr_t)start * DUST_VM_UNIT_SIZE);
            mach_unlock();
            uint64_t t_z0 = dust_prof_now_us();
            memset(ret, 0, aligned_sz);
            dust_prof_add_vm_alloc((uint32_t)(dust_prof_now_us() - t_z0), (uint32_t)aligned_sz);
            return ret;
        }
    }

    DUST_LOGW("vm_alloc_aligned: arena fallback req=%.2fM (arena used=%.2f/%.2fM)",
              (double)aligned_sz / (1024.0 * 1024.0),
              (double)g_arena_used_u * DUST_VM_UNIT_SIZE / (1024.0 * 1024.0),
              (double)g_arena_units * DUST_VM_UNIT_SIZE / (1024.0 * 1024.0));

    /* Overflow fallback: individual SceKernelMemBlock / posix_memalign */
    int slot = -1;
    for (uint32_t i = 0; i < DUST_VM_MAX_FALLBACK; i++) {
        if (!g_vm_fallback[i].in_use) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        mach_unlock();
        DUST_LOGE("vm_alloc_aligned: arena full & out of fallback slots (size=%lu)",
                  (unsigned long)aligned_sz);
        return NULL;
    }

    dust_vm_block_t *blk = &g_vm_fallback[slot];
    memset(blk, 0, sizeof(*blk));

#ifdef __vita__
    size_t raw_sz = ALIGN_UP_SZ(aligned_sz + DUST_VM_ALIGN_SIZE, 0x1000u);
    SceUID uid = sceKernelAllocMemBlock("dust_vm_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                        (SceSize)raw_sz, NULL);
    if (uid < 0) {
        SceKernelAllocMemBlockKernelOpt kopt;
        memset(&kopt, 0, sizeof(kopt));
        kopt.size = sizeof(kopt);
        uid = kuKernelAllocMemBlock("dust_vm_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                    (SceSize)raw_sz, &kopt);
    }
    if (uid < 0) {
        mach_unlock();
        DUST_LOGE("vm_alloc_aligned: fallback kuKernelAllocMemBlock(%lu) failed 0x%x",
                  (unsigned long)raw_sz, (unsigned)uid);
        return NULL;
    }
    void *raw = NULL;
    if (sceKernelGetMemBlockBase(uid, &raw) < 0 || !raw) {
        sceKernelFreeMemBlock(uid);
        mach_unlock();
        return NULL;
    }
    kuKernelMemProtect(raw, raw_sz,
                       KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE | KU_KERNEL_PROT_EXEC);
    blk->uid = uid;
    blk->raw_base = raw;
    blk->raw_size = raw_sz;
    blk->base = ALIGN_UP_PTR(raw, DUST_VM_ALIGN_SIZE);
    blk->size = aligned_sz;
    blk->in_use = 1;
#else
    void *raw = NULL;
    if (posix_memalign(&raw, DUST_VM_ALIGN_SIZE, aligned_sz) != 0 || !raw) {
        mach_unlock();
        return NULL;
    }
    blk->raw_base = raw;
    blk->raw_size = aligned_sz;
    blk->base = (uintptr_t)raw;
    blk->size = aligned_sz;
    blk->in_use = 1;
#endif
    g_fb_used_bytes += aligned_sz;
    g_fb_used_blocks++;
    vm_report_metrics_locked();
    void *ret = (void *)blk->base;
    mach_unlock();
    memset(ret, 0, aligned_sz);
    return ret;
}

static void *vm_alloc_aligned(size_t size) {
    return vm_alloc_aligned_ex(size, DUST_VM_ALIGN_SIZE);
}

/* Claim a fixed address range inside the single arena.
 * If allow_overwrite == 0, fails if any unit in [first_u, first_u+need_u) is already allocated.
 * If allow_overwrite != 0 (POSIX MAP_FIXED), marks any free units allocated and succeeds. */
static int vm_claim_fixed_in_arena(uintptr_t addr, size_t size, int allow_overwrite) {
    if (size == 0) size = DUST_VM_UNIT_SIZE;
    if ((addr & (DUST_VM_UNIT_SIZE - 1u)) != 0) return -1;
    size_t aligned_sz = ALIGN_UP_SZ(size, DUST_VM_UNIT_SIZE);
    uint32_t need_u = (uint32_t)(aligned_sz / DUST_VM_UNIT_SIZE);

    mach_lock();
    if (!g_arena_inited) vm_arena_init_locked();
    if (!g_arena_base || addr < g_arena_base) {
        mach_unlock();
        return -1;
    }
    uintptr_t arena_end = g_arena_base + (uintptr_t)g_arena_units * DUST_VM_UNIT_SIZE;
    if (addr + aligned_sz > arena_end) {
        mach_unlock();
        return -1;
    }
    uint32_t first_u = (uint32_t)((addr - g_arena_base) / DUST_VM_UNIT_SIZE);
    if (!allow_overwrite) {
        for (uint32_t i = 0; i < need_u; i++) {
            if (bmp_test(first_u + i)) {
                mach_unlock();
                return -2; /* range already occupied */
            }
        }
    }
    for (uint32_t i = 0; i < need_u; i++) {
        if (!bmp_test(first_u + i)) {
            bmp_set(first_u + i);
            g_arena_used_u++;
        }
    }
    if (g_arena_used_u > g_arena_peak_u) g_arena_peak_u = g_arena_used_u;
    vm_report_metrics_locked();
    mach_unlock();
    return 0;
}

static int vm_free_aligned(void *addr, size_t size) {
    if (!addr) return 0;
    uintptr_t ptr = (uintptr_t)addr;

    mach_lock();
    /* Fast path: exact 16 KB unit-granularity partial/full unmap inside single arena */
    if (g_arena_base && ptr >= g_arena_base) {
        uintptr_t arena_end = g_arena_base + (uintptr_t)g_arena_units * DUST_VM_UNIT_SIZE;
        if (ptr < arena_end) {
            uintptr_t start_off = ptr - g_arena_base;
            uint32_t first_u = 0;
            uint32_t end_u = 0;
            if ((start_off & (DUST_VM_UNIT_SIZE - 1u)) == 0) {
                size_t free_sz = (size > 0) ? ALIGN_UP_SZ(size, DUST_VM_UNIT_SIZE) : DUST_VM_UNIT_SIZE;
                first_u = (uint32_t)(start_off / DUST_VM_UNIT_SIZE);
                end_u = first_u + (uint32_t)(free_sz / DUST_VM_UNIT_SIZE);
            } else if (size > 0) {
                /* Sub-unit start: only free units fully covered by [ptr, ptr+size) */
                uintptr_t u_start = ALIGN_UP_PTR(start_off, DUST_VM_UNIT_SIZE);
                uintptr_t u_end = (start_off + size) & ~(uintptr_t)(DUST_VM_UNIT_SIZE - 1u);
                if (u_end <= u_start) {
                    mach_unlock();
                    return 0;
                }
                first_u = (uint32_t)(u_start / DUST_VM_UNIT_SIZE);
                end_u = (uint32_t)(u_end / DUST_VM_UNIT_SIZE);
            } else {
                mach_unlock();
                return 0;
            }
            if (end_u > g_arena_units) end_u = g_arena_units;
            for (uint32_t u = first_u; u < end_u; u++) {
                if (bmp_test(u)) {
                    bmp_clear(u);
                    if (g_arena_used_u > 0) g_arena_used_u--;
                }
            }
            if (first_u < g_arena_hint) g_arena_hint = first_u;
            vm_report_metrics_locked();
            mach_unlock();
            return 0;
        }
    }

    /* Fallback blocks: free when unmapping full block (round unmap size up to
     * DUST_VM_UNIT_SIZE to match blk->size alignment, fixing permanent fallback leaks
     * when Mono passes 4 KB-aligned munmap lengths for 16 KB-rounded blocks). */
    for (uint32_t i = 0; i < DUST_VM_MAX_FALLBACK; i++) {
        dust_vm_block_t *blk = &g_vm_fallback[i];
        if (blk->in_use && ptr >= blk->base && ptr < blk->base + blk->size) {
            size_t req_free = (size > 0) ? ALIGN_UP_SZ(size, DUST_VM_UNIT_SIZE) : blk->size;
            if (ptr == blk->base && req_free >= blk->size) {
#ifdef __vita__
                if (blk->uid >= 0) sceKernelFreeMemBlock(blk->uid);
#else
                free(blk->raw_base);
#endif
                if (g_fb_used_bytes >= blk->size) g_fb_used_bytes -= blk->size;
                if (g_fb_used_blocks > 0) g_fb_used_blocks--;
                blk->in_use = 0;
                vm_report_metrics_locked();
            }
            mach_unlock();
            return 0;
        }
    }
    mach_unlock();
    return 0;
}

static int shim_vm_allocate(uint32_t task, uintptr_t *address, size_t size, int flags) {
    (void)task;
    if (!address) return 4; /* KERN_INVALID_ARGUMENT */
    if ((flags & 1) == 0 && *address != 0) {
        /* VM_FLAGS_FIXED */
        if (vm_claim_fixed_in_arena(*address, size, 0) != 0) {
            return 3; /* KERN_NO_SPACE */
        }
        size_t aligned_sz = ALIGN_UP_SZ(size ? size : DUST_VM_UNIT_SIZE, DUST_VM_UNIT_SIZE);
        memset((void *)*address, 0, aligned_sz);
        return 0;
    }
    void *p = vm_alloc_aligned(size);
    if (!p) return 3; /* KERN_NO_SPACE */
    *address = (uintptr_t)p;
    return 0; /* KERN_SUCCESS */
}

static int shim_vm_deallocate(uint32_t task, uintptr_t address, size_t size) {
    (void)task;
    return vm_free_aligned((void *)address, size);
}

static int shim_vm_remap(uint32_t target_task, uintptr_t *target_address, size_t size,
                         uintptr_t mask, int flags, uint32_t src_task, uintptr_t src_address,
                         int copy, int *cur_prot, int *max_prot, int inheritance) {
    (void)target_task; (void)mask; (void)src_task; (void)copy; (void)inheritance;
    if (!target_address) return 4; /* KERN_INVALID_ARGUMENT */

    size_t copy_sz = size;
    size_t aligned_sz = ALIGN_UP_SZ(size ? size : DUST_VM_UNIT_SIZE, DUST_VM_UNIT_SIZE);
    void *p = NULL;

    if ((flags & 1) == 0 && *target_address != 0) {
        /* VM_FLAGS_FIXED: Mono AOT trampoline allocator places code_page at EXACTLY
         * data_page + 0x4000 so ARM PC-relative `sub lr, lr, #0x4000` indexes data_page. */
        if (vm_claim_fixed_in_arena(*target_address, aligned_sz, 0) != 0) {
            return 3; /* KERN_NO_SPACE -> Mono retries with a fresh vm_allocate */
        }
        p = (void *)*target_address;
    } else {
        p = vm_alloc_aligned(aligned_sz);
        if (!p) return 3;
        *target_address = (uintptr_t)p;
    }

    if (src_address && copy_sz > 0) {
        memcpy(p, (const void *)src_address, copy_sz);
        if (aligned_sz > copy_sz) {
            memset((uint8_t *)p + copy_sz, 0, aligned_sz - copy_sz);
        }
    } else {
        memset(p, 0, aligned_sz);
    }

#ifdef __vita__
    /* Clean D-cache & invalidate I-cache so remapped ARM trampoline code executes cleanly */
    kuKernelFlushCaches(p, aligned_sz);
#endif

    if (cur_prot) *cur_prot = 5; /* VM_PROT_READ | VM_PROT_EXEC */
    if (max_prot) *max_prot = 7; /* VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC */
    return 0; /* KERN_SUCCESS */
}

static void *shim_mmap_common(void *addr, size_t length, int prot, int flags, int fd, int64_t offset) {
    size_t aligned_sz = ALIGN_UP_SZ(length ? length : DUST_VM_UNIT_SIZE, DUST_VM_UNIT_SIZE);
    void *p = NULL;

    /* Darwin MAP_FIXED == 0x0010 */
    if ((flags & 0x0010) && addr != NULL) {
        if (vm_claim_fixed_in_arena((uintptr_t)addr, aligned_sz, 1) == 0) {
            p = addr;
            memset(p, 0, aligned_sz);
        }
    }
    if (!p) {
        p = vm_alloc_aligned(length);
        if (!p) return (void *)(intptr_t)-1;
    }

    /* Support file-backed mmap (used by Mono AOT for *.aotdata.armv7) */
    if (fd >= 0 && length > 0) {
        off_t saved = lseek(fd, 0, SEEK_CUR);
        if (lseek(fd, (off_t)offset, SEEK_SET) != (off_t)-1) {
            uint8_t *dst = (uint8_t *)p;
            size_t rem = length;
            while (rem > 0) {
                ssize_t n = read(fd, dst, rem);
                if (n <= 0) break;
                dst += (size_t)n;
                rem -= (size_t)n;
            }
        }
        if (saved != (off_t)-1) {
            (void)lseek(fd, saved, SEEK_SET);
        }
    }
#ifdef __vita__
    if (prot & 4 /* PROT_EXEC */) {
        kuKernelFlushCaches(p, aligned_sz);
    }
#else
    (void)prot;
#endif
    return p;
}

#ifdef __vita__
/* Apple ARMv7 ABI aligns 64-bit off_t to 4 bytes on the stack ([sp+4..11]),
 * whereas Vita AAPCS aligns int64_t to 8 bytes ([sp+8..15]). Receive offset as
 * two 32-bit halves so non-zero file offsets in mmap never read shifted garbage. */
static void *shim_mmap(void *addr, size_t length, int prot, int flags, int fd,
                       uint32_t offset_lo, uint32_t offset_hi) {
    int64_t offset = (int64_t)(((uint64_t)offset_hi << 32) | (uint64_t)offset_lo);
    return shim_mmap_common(addr, length, prot, flags, fd, offset);
}
#else
static void *shim_mmap(void *addr, size_t length, int prot, int flags, int fd, int64_t offset) {
    return shim_mmap_common(addr, length, prot, flags, fd, offset);
}
#endif

static int shim_munmap(void *addr, size_t length) {
    return vm_free_aligned(addr, length);
}

static int shim_mprotect(void *addr, size_t len, int prot) {
#ifdef __vita__
    if (addr && len > 0 && (prot & 4 /* PROT_EXEC */)) {
        /* Flush ARM Cortex-A9 I/D caches so newly written Mono AOT trampolines execute cleanly */
        kuKernelFlushCaches(addr, len);
    }
#else
    (void)addr; (void)len; (void)prot;
#endif
    return 0;
}

static int shim_madvise(void *addr, size_t len, int advice) {
    (void)addr; (void)len; (void)advice;
    return 0;
}

/* --------------------------------------------------------------------------
 * Mach Time, Ports, Atomics, Dispatch
 * -------------------------------------------------------------------------- */
static uint32_t g_mach_task_self = 0x103u;

static uint64_t shim_mach_absolute_time(void) {
#ifdef __vita__
    return sceKernelGetProcessTimeWide() * 1000ULL; /* nanoseconds */
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

typedef struct {
    uint32_t numer;
    uint32_t denom;
} dust_mach_timebase_info_t;

static int shim_mach_timebase_info(dust_mach_timebase_info_t *info) {
    if (info) {
        info->numer = 1;
        info->denom = 1;
    }
    return 0;
}

static uint32_t shim_mach_host_self(void) { return 0x201u; }
static int shim_mach_port_deallocate(uint32_t task, uint32_t name) { (void)task; (void)name; return 0; }
static int shim_host_get_clock_service(uint32_t host, int id, uint32_t *clock_serv) {
    (void)host; (void)id;
    if (clock_serv) *clock_serv = 0x301u;
    return 0;
}

typedef struct {
    uint32_t tv_sec;
    int32_t  tv_nsec;
} dust_mach_timespec_t;

static int shim_clock_get_time(uint32_t clock_serv, dust_mach_timespec_t *cur_time) {
    (void)clock_serv;
    if (cur_time) {
        uint64_t ns = shim_mach_absolute_time();
        cur_time->tv_sec = (uint32_t)(ns / 1000000000ULL);
        cur_time->tv_nsec = (int32_t)(ns % 1000000000ULL);
    }
    return 0;
}

static int shim_clock_sleep(uint32_t clock_serv, int sleep_type, dust_mach_timespec_t sleep_time,
                            dust_mach_timespec_t *wake_time) {
    (void)clock_serv; (void)sleep_type; (void)wake_time;
    uint64_t us = (uint64_t)sleep_time.tv_sec * 1000000ULL + (uint64_t)sleep_time.tv_nsec / 1000ULL;
    volatile char sp_mark = 0;
    void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
    if (us > 0) {
#ifdef __vita__
        sceKernelDelayThread((SceUInt)us);
#else
        usleep((useconds_t)us);
#endif
    }
    dust_mach_gc_leave_blocking(tok);
    return 0;
}

static int32_t shim_OSAtomicAdd32(int32_t amount, volatile int32_t *val) {
    return __atomic_add_fetch(val, amount, __ATOMIC_RELAXED);
}

static int32_t shim_OSAtomicAdd32Barrier(int32_t amount, volatile int32_t *val) {
    return __atomic_add_fetch(val, amount, __ATOMIC_SEQ_CST);
}

/* ObjC Block layout for dispatch_async */
typedef struct {
    void *isa;
    int   flags;
    int   reserved;
    void (*invoke)(void *);
} dust_block_t;

static void shim_dispatch_async(void *queue, void *block) {
    (void)queue;
    if (block) {
        dust_block_t *b = (dust_block_t *)block;
        if (b->invoke) b->invoke(block);
    }
}

/* --------------------------------------------------------------------------
 * Mach Semaphores (backed by sceKernelCreateSema on Vita, condvar on host)
 * -------------------------------------------------------------------------- */
typedef struct {
#ifdef __vita__
    SceUID sema;
#else
    pthread_mutex_t mtx;
    pthread_cond_t  cond;
    int             count;
#endif
} dust_mach_sema_t;

static int shim_semaphore_create(uint32_t task, uintptr_t *semaphore, int policy, int value) {
    (void)task; (void)policy;
    if (!semaphore) return 4;
    dust_mach_sema_t *s = (dust_mach_sema_t *)calloc(1, sizeof(dust_mach_sema_t));
    if (!s) return 3;
#ifdef __vita__
    s->sema = sceKernelCreateSema("dust_sema", 0, value, 0x7FFFFFFF, NULL);
    if (s->sema < 0) {
        free(s);
        return 3;
    }
#else
    pthread_mutex_init(&s->mtx, NULL);
    pthread_cond_init(&s->cond, NULL);
    s->count = value;
#endif
    *semaphore = (uintptr_t)s;
    return 0;
}

static int shim_semaphore_destroy(uint32_t task, uintptr_t semaphore) {
    (void)task;
    dust_mach_sema_t *s = (dust_mach_sema_t *)semaphore;
    if (!s) return 0;
#ifdef __vita__
    if (s->sema >= 0) sceKernelDeleteSema(s->sema);
#else
    pthread_cond_destroy(&s->cond);
    pthread_mutex_destroy(&s->mtx);
#endif
    free(s);
    return 0;
}

static int shim_semaphore_signal(uintptr_t semaphore) {
    dust_mach_sema_t *s = (dust_mach_sema_t *)semaphore;
    if (!s) return 4;
#ifdef __vita__
    sceKernelSignalSema(s->sema, 1);
#else
    pthread_mutex_lock(&s->mtx);
    s->count++;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->mtx);
#endif
    return 0;
}

static int shim_semaphore_wait(uintptr_t semaphore) {
    dust_mach_sema_t *s = (dust_mach_sema_t *)semaphore;
    if (!s) return 4;
    volatile char sp_mark = 0;
    void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
#ifdef __vita__
    int r = sceKernelWaitSema(s->sema, 1, NULL);
    dust_mach_gc_leave_blocking(tok);
    return (r >= 0) ? 0 : 14; /* KERN_ABORTED */
#else
    pthread_mutex_lock(&s->mtx);
    while (s->count <= 0) pthread_cond_wait(&s->cond, &s->mtx);
    s->count--;
    pthread_mutex_unlock(&s->mtx);
    dust_mach_gc_leave_blocking(tok);
    return 0;
#endif
}

static int shim_semaphore_timedwait(uintptr_t semaphore, dust_mach_timespec_t wait_time) {
    dust_mach_sema_t *s = (dust_mach_sema_t *)semaphore;
    if (!s) return 4;
    volatile char sp_mark = 0;
    void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
#ifdef __vita__
    SceUInt timeout = (SceUInt)((uint64_t)wait_time.tv_sec * 1000000ULL + (uint64_t)wait_time.tv_nsec / 1000ULL);
    int r = sceKernelWaitSema(s->sema, 1, &timeout);
    dust_mach_gc_leave_blocking(tok);
    if (r >= 0) return 0;
    return 49; /* KERN_OPERATION_TIMED_OUT */
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += wait_time.tv_sec;
    ts.tv_nsec += wait_time.tv_nsec;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&s->mtx);
    int rc = 0;
    while (s->count <= 0 && rc == 0) rc = pthread_cond_timedwait(&s->cond, &s->mtx, &ts);
    if (s->count > 0) { s->count--; rc = 0; }
    pthread_mutex_unlock(&s->mtx);
    dust_mach_gc_leave_blocking(tok);
    return (rc == 0) ? 0 : 49;
#endif
}

/* --------------------------------------------------------------------------
 * Thread Registry & Mach Thread / Mono SGen GC support
 * -------------------------------------------------------------------------- */
#define MAX_TRACKED_THREADS 64

typedef struct {
    int       active;
    pthread_t pt;
    uint32_t  mach_port;
#ifdef __vita__
    SceUID    vita_tid;
#endif
    void     *stack_addr; /* top of stack (high address) as Darwin pthread_get_stackaddr_np expects */
    size_t    stack_size;
    uintptr_t live_sp;    /* last observed SP at safepoint/blocking shim for SGen GC stack scanning */
    uint32_t  saved_regs[8]; /* callee-saved r4-r11 captured at safepoint */
    volatile int suspend_count;
    volatile int in_safepoint;
    char      name[64];
} dust_thread_entry_t;

volatile int g_dust_gc_stw_pending = 0;

static dust_thread_entry_t g_threads[MAX_TRACKED_THREADS];
static uint32_t            g_next_mach_port = 0x1000u;

static dust_thread_entry_t *find_thread_by_pt_locked(pthread_t pt) {
    for (int i = 0; i < MAX_TRACKED_THREADS; i++) {
        if (g_threads[i].active && pthread_equal(g_threads[i].pt, pt)) {
            return &g_threads[i];
        }
    }
    return NULL;
}

static dust_thread_entry_t *find_thread_by_port_locked(uint32_t port) {
    for (int i = 0; i < MAX_TRACKED_THREADS; i++) {
        if (g_threads[i].active && g_threads[i].mach_port == port) {
            return &g_threads[i];
        }
    }
    return NULL;
}

static dust_thread_entry_t *register_thread_locked(pthread_t pt, void *stack_top, size_t stack_sz) {
#ifdef __vita__
    SceUID cur_tid = sceKernelGetThreadId();
#endif
    dust_thread_entry_t *e = find_thread_by_pt_locked(pt);
    if (e) {
#ifdef __vita__
        if (e->vita_tid == cur_tid) {
            return e;
        }
        /* Reused pthread_t handle from a thread that exited via pthread_exit():
         * overwrite the stale slot with the new thread's real stack bounds. */
        memset(e, 0, sizeof(*e));
#else
        return e;
#endif
    } else {
        for (int i = 0; i < MAX_TRACKED_THREADS; i++) {
            if (!g_threads[i].active) {
                e = &g_threads[i];
                memset(e, 0, sizeof(*e));
                break;
            }
        }
    }
    if (!e) return NULL;

    e->active = 1;
    e->pt = pt;
    e->mach_port = g_next_mach_port++;
#ifdef __vita__
    e->vita_tid = cur_tid;
    if (!stack_top) {
        SceKernelThreadInfo tinfo;
        memset(&tinfo, 0, sizeof(tinfo));
        tinfo.size = sizeof(tinfo);
        if (sceKernelGetThreadInfo(e->vita_tid, &tinfo) >= 0 &&
            tinfo.stack && tinfo.stackSize > 0) {
            stack_top = (void *)((uintptr_t)tinfo.stack + (uintptr_t)tinfo.stackSize);
            stack_sz = (size_t)tinfo.stackSize;
        }
    }
#endif
    if (!stack_top) {
        volatile char stack_probe = 0;
        uintptr_t sp = ((uintptr_t)&stack_probe + 0x100u) & ~(uintptr_t)0x7u;
        stack_top = (void *)sp;
    }
    e->stack_addr = stack_top;
    e->stack_size = stack_sz ? stack_sz : (512u * 1024u);
    {
        volatile char cur_sp = 0;
        e->live_sp = (uintptr_t)&cur_sp;
    }
    return e;
}

void dust_mach_gc_register_current_thread(void *stack_base, size_t stack_size) {
    mach_lock();
    void *top = stack_base ? (void *)((uintptr_t)stack_base + stack_size) : NULL;
    register_thread_locked(pthread_self(), top, stack_size);
    mach_unlock();
}

static inline void capture_callee_regs(uint32_t out[8]) {
#if defined(__arm__)
    __asm__ volatile(
        "str r4,  [%0, #0]\n"
        "str r5,  [%0, #4]\n"
        "str r6,  [%0, #8]\n"
        "str r7,  [%0, #12]\n"
        "str r8,  [%0, #16]\n"
        "str r9,  [%0, #20]\n"
        "str r10, [%0, #24]\n"
        "str r11, [%0, #28]\n"
        :: "r"(out) : "memory"
    );
#else
    memset(out, 0, 8 * sizeof(uint32_t));
#endif
}

__attribute__((noinline))
void *dust_mach_gc_enter_blocking(uintptr_t sp) {
    volatile uint32_t regs[8];
    capture_callee_regs((uint32_t *)regs);
    pthread_t self = pthread_self();
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_pt_locked(self);
    if (e) {
        uintptr_t use_sp = (sp && sp < (uintptr_t)&regs[0]) ? sp : (uintptr_t)&regs[0];
        for (int i = 0; i < 8; i++) e->saved_regs[i] = regs[i];
        __atomic_store_n(&e->live_sp, use_sp, __ATOMIC_RELEASE);
        __atomic_store_n(&e->in_safepoint, 1, __ATOMIC_RELEASE);
    }
    mach_unlock();
    return (void *)e;
}

__attribute__((noinline))
void dust_mach_gc_leave_blocking(void *token) {
    dust_thread_entry_t *e = (dust_thread_entry_t *)token;
    if (!e) return;
    int spins = 0;
    while (__atomic_load_n(&e->suspend_count, __ATOMIC_ACQUIRE) > 0 && spins < 10000) {
#ifdef __vita__
        sceKernelDelayThread(100);
#else
        usleep(100);
#endif
        spins++;
    }
    __atomic_store_n(&e->in_safepoint, 0, __ATOMIC_RELEASE);
}

__attribute__((noinline))
void dust_mach_gc_safepoint_slow(void) {
    volatile uint32_t regs[8];
    capture_callee_regs((uint32_t *)regs);
    pthread_t self = pthread_self();
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_pt_locked(self);
    mach_unlock();
    if (!e) return;
    if (__atomic_load_n(&e->suspend_count, __ATOMIC_ACQUIRE) <= 0) return;
    for (int i = 0; i < 8; i++) e->saved_regs[i] = regs[i];
    __atomic_store_n(&e->live_sp, (uintptr_t)&regs[0], __ATOMIC_RELEASE);
    __atomic_store_n(&e->in_safepoint, 1, __ATOMIC_RELEASE);
    int spins = 0;
    while (__atomic_load_n(&e->suspend_count, __ATOMIC_ACQUIRE) > 0 && spins < 10000) {
#ifdef __vita__
        sceKernelDelayThread(100);
#else
        usleep(100);
#endif
        spins++;
    }
    __atomic_store_n(&e->in_safepoint, 0, __ATOMIC_RELEASE);
}

void dust_mach_gc_record_sp(uintptr_t sp) {
    pthread_t self = pthread_self();
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_pt_locked(self);
    if (e) {
        __atomic_store_n(&e->live_sp, sp, __ATOMIC_RELEASE);
    }
    mach_unlock();
}

void dust_mach_gc_wait_if_suspended(void) {
    dust_mach_gc_safepoint_slow();
}

static uint32_t shim_mach_thread_self(void) {
    mach_lock();
    dust_thread_entry_t *e = register_thread_locked(pthread_self(), NULL, 512u * 1024u);
    uint32_t port = e ? e->mach_port : 0x1000u;
    mach_unlock();
    return port;
}

static void *shim_pthread_get_stackaddr_np(pthread_t thread) {
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_pt_locked(thread);
    if (pthread_equal(thread, pthread_self())) {
#ifdef __vita__
        if (!e || e->vita_tid != sceKernelGetThreadId()) {
            e = register_thread_locked(thread, NULL, 512u * 1024u);
        }
#else
        if (!e) e = register_thread_locked(thread, NULL, 512u * 1024u);
#endif
    }
    void *addr = e ? e->stack_addr : NULL;
    mach_unlock();
    return addr;
}

static size_t shim_pthread_get_stacksize_np(pthread_t thread) {
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_pt_locked(thread);
    if (pthread_equal(thread, pthread_self())) {
#ifdef __vita__
        if (!e || e->vita_tid != sceKernelGetThreadId()) {
            e = register_thread_locked(thread, NULL, 512u * 1024u);
        }
#else
        if (!e) e = register_thread_locked(thread, NULL, 512u * 1024u);
#endif
    }
    size_t sz = e ? e->stack_size : (512u * 1024u);
    mach_unlock();
    return sz;
}

static int shim_task_threads(uint32_t task, uint32_t **act_list, uint32_t *act_list_cnt) {
    (void)task;
    mach_lock();
    uint32_t count = 0;
    for (int i = 0; i < MAX_TRACKED_THREADS; i++) {
        if (g_threads[i].active) count++;
    }
    uint32_t *arr = (uint32_t *)vm_alloc_aligned(count * sizeof(uint32_t) + 64);
    uint32_t idx = 0;
    if (arr) {
        for (int i = 0; i < MAX_TRACKED_THREADS; i++) {
            if (g_threads[i].active) arr[idx++] = g_threads[i].mach_port;
        }
    }
    mach_unlock();
    if (act_list) *act_list = arr;
    if (act_list_cnt) *act_list_cnt = idx;
    return 0;
}

static uint64_t g_gc_stw_start_us = 0;

static int shim_thread_suspend(uint32_t target_thread) {
    pthread_t self = pthread_self();
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_port_locked(target_thread);
    int wait_for_sp = 0;
    if (e) {
        int prev = __atomic_fetch_add(&g_dust_gc_stw_pending, 1, __ATOMIC_SEQ_CST);
        if (prev == 0) {
            g_gc_stw_start_us = dust_prof_now_us();
        }
        __atomic_add_fetch(&e->suspend_count, 1, __ATOMIC_SEQ_CST);
        if (!pthread_equal(e->pt, self)) {
            wait_for_sp = 1;
        }
    }
    mach_unlock();
    if (wait_for_sp && e) {
        int spins = 0;
        while (__atomic_load_n(&e->active, __ATOMIC_ACQUIRE) &&
               __atomic_load_n(&e->in_safepoint, __ATOMIC_ACQUIRE) == 0 &&
               spins < 2000) {
#ifdef __vita__
            sceKernelDelayThread(50);
#else
            usleep(50);
#endif
            spins++;
        }
        if (spins >= 2000) {
            static int s_sp_warn = 0;
            if (s_sp_warn < 5) {
                s_sp_warn++;
                DUST_LOGW("[GC] thread_suspend(port=0x%x '%s') timed out waiting for safepoint",
                          target_thread, e->name[0] ? e->name : "?");
            }
        }
    }
    return 0;
}

static int shim_thread_resume(uint32_t target_thread) {
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_port_locked(target_thread);
    if (e && __atomic_load_n(&e->suspend_count, __ATOMIC_ACQUIRE) > 0) {
        __atomic_sub_fetch(&e->suspend_count, 1, __ATOMIC_SEQ_CST);
        int cur = __atomic_load_n(&g_dust_gc_stw_pending, __ATOMIC_ACQUIRE);
        if (cur > 0) {
            int rem = __atomic_sub_fetch(&g_dust_gc_stw_pending, 1, __ATOMIC_SEQ_CST);
            if (rem == 0 && g_gc_stw_start_us != 0) {
                uint64_t now = dust_prof_now_us();
                if (now > g_gc_stw_start_us) {
                    dust_prof_add_gc_stw((uint32_t)(now - g_gc_stw_start_us));
                }
                g_gc_stw_start_us = 0;
            }
        }
    }
    mach_unlock();
    return 0;
}

static int shim_thread_get_state(uint32_t target_thread, int flavor, uint32_t *old_state, uint32_t *old_state_cnt) {
    (void)flavor;
    if (old_state && old_state_cnt && *old_state_cnt > 0) {
        memset(old_state, 0, (*old_state_cnt) * sizeof(uint32_t));
        mach_lock();
        dust_thread_entry_t *e = find_thread_by_port_locked(target_thread);
        if (e && *old_state_cnt >= 16) {
            /* ARM_THREAD_STATE: r4..r11 at indices 4..11, r13 (SP) at index 13. */
            for (int i = 0; i < 8; i++) {
                old_state[4 + i] = e->saved_regs[i];
            }
            uintptr_t top = (uintptr_t)e->stack_addr;
            uintptr_t bottom = (top > e->stack_size) ? (top - e->stack_size) : 0u;
            uintptr_t live = __atomic_load_n(&e->live_sp, __ATOMIC_ACQUIRE);
            uintptr_t sp;
            if (live > bottom + 64u && live < top) {
                sp = (live > bottom + 1024u) ? (live - 1024u) : (bottom + 64u);
            } else {
                sp = (top > bottom + 32768u) ? (top - 32768u) : (bottom + 64u);
            }
            if (sp >= top && top > 64u) sp = top - 64u;
            sp &= ~(uintptr_t)0x7u;
            old_state[13] = (uint32_t)sp;
        }
        mach_unlock();
    }
    return 0;
}

static int shim_thread_set_state(uint32_t target_thread, int flavor, uint32_t *new_state, uint32_t new_state_cnt) {
    (void)target_thread; (void)flavor; (void)new_state; (void)new_state_cnt;
    return 0;
}

static int shim_thread_info(uint32_t target_thread, int flavor, int32_t *info, uint32_t *info_cnt) {
    (void)target_thread; (void)flavor;
    if (info && info_cnt && *info_cnt > 0) {
        memset(info, 0, (*info_cnt) * sizeof(int32_t));
    }
    return 0;
}

static int shim_thread_abort(uint32_t target_thread) { (void)target_thread; return 0; }
static int shim_thread_abort_safely(uint32_t target_thread) { (void)target_thread; return 0; }
static int shim_task_for_pid(uint32_t target, int pid, uint32_t *t) {
    (void)target; (void)pid;
    if (t) *t = g_mach_task_self;
    return 0;
}
static int shim_task_info(uint32_t target, int flavor, int32_t *info, uint32_t *info_cnt) {
    (void)target; (void)flavor;
    if (info && info_cnt && *info_cnt > 0) {
        memset(info, 0, (*info_cnt) * sizeof(int32_t));
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Darwin-ABI-Safe Pthread Wrappers
 * -------------------------------------------------------------------------- */
#define DUST_PTH_MAGIC 0x44555354u

typedef struct {
    uint32_t magic;
    uint32_t pad;
    void    *impl;
} dust_darwin_handle_t;

typedef struct {
    uint32_t magic;
    int      type;
} dust_darwin_mutexattr_t;

typedef struct {
    uint32_t magic;
    size_t   stack_size;
} dust_darwin_attr_t;

static pthread_mutex_t *ensure_darwin_mutex(void *raw) {
    if (!raw) return NULL;
    dust_darwin_handle_t *h = (dust_darwin_handle_t *)raw;
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) == DUST_PTH_MAGIC && h->impl) {
        return (pthread_mutex_t *)h->impl;
    }
    mach_lock();
    if (h->magic != DUST_PTH_MAGIC || !h->impl) {
        pthread_mutex_t *m = (pthread_mutex_t *)calloc(1, sizeof(pthread_mutex_t));
        if (m) {
            pthread_mutex_init(m, NULL);
            h->impl = m;
            __atomic_store_n(&h->magic, DUST_PTH_MAGIC, __ATOMIC_RELEASE);
        }
    }
    mach_unlock();
    return (pthread_mutex_t *)h->impl;
}

static pthread_cond_t *ensure_darwin_cond(void *raw) {
    if (!raw) return NULL;
    dust_darwin_handle_t *h = (dust_darwin_handle_t *)raw;
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) == DUST_PTH_MAGIC && h->impl) {
        return (pthread_cond_t *)h->impl;
    }
    mach_lock();
    if (h->magic != DUST_PTH_MAGIC || !h->impl) {
        pthread_cond_t *c = (pthread_cond_t *)calloc(1, sizeof(pthread_cond_t));
        if (c) {
            pthread_cond_init(c, NULL);
            h->impl = c;
            __atomic_store_n(&h->magic, DUST_PTH_MAGIC, __ATOMIC_RELEASE);
        }
    }
    mach_unlock();
    return (pthread_cond_t *)h->impl;
}

static int shim_pthread_mutexattr_init(void *attr) {
    if (!attr) return EINVAL;
    dust_darwin_mutexattr_t *a = (dust_darwin_mutexattr_t *)attr;
    a->magic = DUST_PTH_MAGIC;
    a->type = 0; /* PTHREAD_MUTEX_NORMAL */
    return 0;
}
static int shim_pthread_mutexattr_destroy(void *attr) { (void)attr; return 0; }
static int shim_pthread_mutexattr_settype(void *attr, int type) {
    if (!attr) return EINVAL;
    ((dust_darwin_mutexattr_t *)attr)->type = type;
    return 0;
}

static int shim_pthread_mutex_init(void *mutex, const void *attr) {
    if (!mutex) return EINVAL;
    dust_darwin_handle_t *h = (dust_darwin_handle_t *)mutex;
    pthread_mutex_t *m = (pthread_mutex_t *)calloc(1, sizeof(pthread_mutex_t));
    if (!m) return ENOMEM;
    pthread_mutexattr_t native_attr;
    pthread_mutexattr_init(&native_attr);
    if (attr && ((const dust_darwin_mutexattr_t *)attr)->magic == DUST_PTH_MAGIC) {
        /* Darwin: PTHREAD_MUTEX_RECURSIVE == 2 */
        if (((const dust_darwin_mutexattr_t *)attr)->type == 2) {
            pthread_mutexattr_settype(&native_attr, PTHREAD_MUTEX_RECURSIVE);
        }
    }
    int rc = pthread_mutex_init(m, &native_attr);
    pthread_mutexattr_destroy(&native_attr);
    if (rc != 0) { free(m); return rc; }
    h->impl = m;
    __atomic_store_n(&h->magic, DUST_PTH_MAGIC, __ATOMIC_RELEASE);
    return 0;
}

static int shim_pthread_mutex_destroy(void *mutex) {
    if (!mutex) return EINVAL;
    dust_darwin_handle_t *h = (dust_darwin_handle_t *)mutex;
    if (h->magic == DUST_PTH_MAGIC && h->impl) {
        pthread_mutex_destroy((pthread_mutex_t *)h->impl);
        free(h->impl);
        h->impl = NULL;
        h->magic = 0;
    }
    return 0;
}

static int native_err_to_darwin(int rc) {
    if (rc == 0) return 0;
#ifdef ETIMEDOUT
    if (rc == ETIMEDOUT) return 60; /* Darwin ETIMEDOUT */
#endif
#ifdef EAGAIN
    if (rc == EAGAIN) return 35; /* Darwin EAGAIN */
#endif
#ifdef EDEADLK
    if (rc == EDEADLK) return 11; /* Darwin EDEADLK */
#endif
#ifdef ENOSYS
    if (rc == ENOSYS) return 78; /* Darwin ENOSYS */
#endif
    return rc;
}

static int shim_pthread_mutex_lock(void *mutex) {
    dust_mach_gc_poll_safepoint();
    pthread_mutex_t *m = ensure_darwin_mutex(mutex);
    if (!m) return EINVAL;
    int rc = pthread_mutex_trylock(m);
    if (rc == 0) return 0;
    if (rc == EBUSY) {
        volatile char sp_mark = 0;
        void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
        rc = pthread_mutex_lock(m);
        dust_mach_gc_leave_blocking(tok);
    }
    return native_err_to_darwin(rc);
}
static int shim_pthread_mutex_trylock(void *mutex) {
    dust_mach_gc_poll_safepoint();
    pthread_mutex_t *m = ensure_darwin_mutex(mutex);
    return m ? native_err_to_darwin(pthread_mutex_trylock(m)) : EINVAL;
}
static int shim_pthread_mutex_unlock(void *mutex) {
    pthread_mutex_t *m = ensure_darwin_mutex(mutex);
    return m ? native_err_to_darwin(pthread_mutex_unlock(m)) : EINVAL;
}

static int shim_pthread_cond_init(void *cond, const void *attr) {
    (void)attr;
    if (!cond) return EINVAL;
    dust_darwin_handle_t *h = (dust_darwin_handle_t *)cond;
    pthread_cond_t *c = (pthread_cond_t *)calloc(1, sizeof(pthread_cond_t));
    if (!c) return ENOMEM;
    int rc = pthread_cond_init(c, NULL);
    if (rc != 0) { free(c); return rc; }
    h->impl = c;
    __atomic_store_n(&h->magic, DUST_PTH_MAGIC, __ATOMIC_RELEASE);
    return 0;
}

static int shim_pthread_cond_destroy(void *cond) {
    if (!cond) return EINVAL;
    dust_darwin_handle_t *h = (dust_darwin_handle_t *)cond;
    if (h->magic == DUST_PTH_MAGIC && h->impl) {
        pthread_cond_destroy((pthread_cond_t *)h->impl);
        free(h->impl);
        h->impl = NULL;
        h->magic = 0;
    }
    return 0;
}

static int shim_pthread_cond_signal(void *cond) {
    pthread_cond_t *c = ensure_darwin_cond(cond);
    return c ? pthread_cond_signal(c) : EINVAL;
}
static int shim_pthread_cond_broadcast(void *cond) {
    pthread_cond_t *c = ensure_darwin_cond(cond);
    return c ? pthread_cond_broadcast(c) : EINVAL;
}
static int shim_pthread_cond_wait(void *cond, void *mutex) {
    pthread_cond_t *c = ensure_darwin_cond(cond);
    pthread_mutex_t *m = ensure_darwin_mutex(mutex);
    if (!c || !m) return EINVAL;
    volatile char sp_mark = 0;
    void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
    int rc = pthread_cond_wait(c, m);
    dust_mach_gc_leave_blocking(tok);
    return native_err_to_darwin(rc);
}
static int shim_pthread_cond_timedwait(void *cond, void *mutex, const struct timespec *abstime) {
    pthread_cond_t *c = ensure_darwin_cond(cond);
    pthread_mutex_t *m = ensure_darwin_mutex(mutex);
    if (!c || !m) return EINVAL;
    volatile char sp_mark = 0;
    void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
    int rc = pthread_cond_timedwait(c, m, abstime);
    dust_mach_gc_leave_blocking(tok);
    return native_err_to_darwin(rc);
}

static int shim_pthread_attr_init(void *attr) {
    if (!attr) return EINVAL;
    dust_darwin_attr_t *a = (dust_darwin_attr_t *)attr;
    a->magic = DUST_PTH_MAGIC;
    a->stack_size = 512u * 1024u;
    return 0;
}
static int shim_pthread_attr_destroy(void *attr) { (void)attr; return 0; }
static int shim_pthread_attr_getstacksize(const void *attr, size_t *sz) {
    if (!sz) return EINVAL;
    if (attr && ((const dust_darwin_attr_t *)attr)->magic == DUST_PTH_MAGIC) {
        *sz = ((const dust_darwin_attr_t *)attr)->stack_size;
    } else {
        *sz = 512u * 1024u;
    }
    return 0;
}
static int shim_pthread_attr_setstacksize(void *attr, size_t sz) {
    if (!attr) return EINVAL;
    dust_darwin_attr_t *a = (dust_darwin_attr_t *)attr;
    a->magic = DUST_PTH_MAGIC;
    if (sz < 128u * 1024u) sz = 128u * 1024u;
    if (sz > 2u * 1024u * 1024u) sz = 2u * 1024u * 1024u;
    a->stack_size = sz;
    return 0;
}

typedef struct {
    void *(*start)(void *);
    void  *arg;
    size_t stack_size;
} dust_thread_start_t;

static void *dust_thread_trampoline(void *opaque) {
    dust_thread_start_t data = *(dust_thread_start_t *)opaque;
    free(opaque);
#ifdef __vita__
    /* Keep Mono background loaders / GC / finalizer off Core 0 (dedicated to main/GL) */
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(),
                                         SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2);
#endif
    mach_lock();
#ifdef __vita__
    register_thread_locked(pthread_self(), NULL, data.stack_size);
#else
    volatile char stack_probe = 0;
    uintptr_t top = ((uintptr_t)&stack_probe + 0xFFF) & ~(uintptr_t)0xFFF;
    register_thread_locked(pthread_self(), (void *)top, data.stack_size);
#endif
    mach_unlock();

#ifdef __vita__
    void *res = dust_call_darwin_ptr(data.start, data.arg);
#else
    void *res = data.start(data.arg);
#endif

    mach_lock();
    dust_thread_entry_t *e = find_thread_by_pt_locked(pthread_self());
    if (e) e->active = 0;
    mach_unlock();
    return res;
}

static int shim_pthread_create(pthread_t *thread, const void *attr, void *(*start)(void *), void *arg) {
    size_t stksz = 512u * 1024u;
    if (attr && ((const dust_darwin_attr_t *)attr)->magic == DUST_PTH_MAGIC) {
        stksz = ((const dust_darwin_attr_t *)attr)->stack_size;
    }
    pthread_attr_t native_attr;
    pthread_attr_init(&native_attr);
    pthread_attr_setstacksize(&native_attr, stksz);

    dust_thread_start_t *wrap = (dust_thread_start_t *)malloc(sizeof(*wrap));
    if (!wrap) { pthread_attr_destroy(&native_attr); return ENOMEM; }
    wrap->start = start;
    wrap->arg = arg;
    wrap->stack_size = stksz;

    int rc = pthread_create(thread, &native_attr, dust_thread_trampoline, wrap);
    if (rc != 0) free(wrap);
    pthread_attr_destroy(&native_attr);
    return rc;
}

static int shim_pthread_join(pthread_t t, void **ret) {
    volatile char sp_mark = 0;
    void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
    int rc = pthread_join(t, ret);
    dust_mach_gc_leave_blocking(tok);
    return rc;
}
static pthread_t shim_pthread_self(void) { return pthread_self(); }
static int shim_pthread_equal(pthread_t a, pthread_t b) { return pthread_equal(a, b); }
static void shim_pthread_exit(void *retval) {
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_pt_locked(pthread_self());
    if (e) e->active = 0;
    mach_unlock();
    pthread_exit(retval);
}
static int shim_pthread_key_create(pthread_key_t *k, void (*dtor)(void *)) { return pthread_key_create(k, dtor); }
static int shim_pthread_key_delete(pthread_key_t k) { return pthread_key_delete(k); }
static void *shim_pthread_getspecific(pthread_key_t k) { return pthread_getspecific(k); }
static int shim_pthread_setspecific(pthread_key_t k, const void *v) { return pthread_setspecific(k, v); }

static int shim_pthread_kill(pthread_t t, int sig) {
    (void)t;
    return (sig == 0) ? 0 : ESRCH;
}

static int shim_pthread_setname_np(const char *name) {
    if (!name) return 0;
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_pt_locked(pthread_self());
    if (e) {
        strncpy(e->name, name, sizeof(e->name) - 1);
        e->name[sizeof(e->name) - 1] = '\0';
    }
    mach_unlock();
    return 0;
}

static int shim_pthread_getname_np(pthread_t t, char *buf, size_t len) {
    if (!buf || len == 0) return EINVAL;
    mach_lock();
    dust_thread_entry_t *e = find_thread_by_pt_locked(t);
    if (e && e->name[0]) {
        strncpy(buf, e->name, len - 1);
        buf[len - 1] = '\0';
    } else {
        buf[0] = '\0';
    }
    mach_unlock();
    return 0;
}

static int shim_pthread_getschedparam(pthread_t t, int *policy, void *param) {
    (void)t;
    if (policy) *policy = 0;
    if (param) memset(param, 0, sizeof(int));
    return 0;
}
static int shim_pthread_setschedparam(pthread_t t, int policy, const void *param) {
    (void)t; (void)policy; (void)param;
    return 0;
}

static int shim_sched_yield(void) {
#ifdef __vita__
    sceKernelDelayThread(0);
    return 0;
#else
    return sched_yield();
#endif
}
static int shim_sched_get_priority_max(int policy) { (void)policy; return 63; }
static int shim_sched_get_priority_min(int policy) { (void)policy; return 1; }

/* Signal & resource stubs */
static int shim_sigaction(int sig, const void *act, void *oact) { (void)sig; (void)act; (void)oact; return 0; }
static void *shim_signal(int sig, void *handler) { (void)sig; (void)handler; return NULL; }
static int shim_sigprocmask(int how, const void *set, void *oset) { (void)how; (void)set; (void)oset; return 0; }

/*
 * Apple ARMv7 ABI aligns 64-bit integers to 4 bytes (not 8 bytes like Vita AAPCS).
 * Use memcpy into a stack local so GCC NEVER emits aligned NEON vst1.64 [r1 :64]
 * which caused a Data Abort at 0x98b00654 (4-byte aligned stack slot).
 */
typedef struct __attribute__((packed, aligned(4))) {
    uint64_t rlim_cur;
    uint64_t rlim_max;
} dust_rlimit_t;

static int shim_getrlimit(int resource, void *rlp) {
    if (rlp) {
        dust_rlimit_t tmp;
        if (resource == 8) { /* Darwin RLIMIT_NOFILE */
            tmp.rlim_cur = 1024;
            tmp.rlim_max = 4096;
        } else {
            tmp.rlim_cur = 4u * 1024u * 1024u;
            tmp.rlim_max = 4u * 1024u * 1024u;
        }
        memcpy(rlp, &tmp, sizeof(tmp));
    }
    return 0;
}
static int shim_getrusage(int who, void *usage) {
    (void)who;
    if (usage) memset(usage, 0, 72);
    return 0;
}

/* --------------------------------------------------------------------------
 * Initialization & Symbol Export (all 76 symbols in 04_MACH_PTHREAD_GC)
 * -------------------------------------------------------------------------- */
static int g_mach_gc_initialized = 0;

int dust_mach_gc_init(void) {
    if (g_mach_gc_initialized) return 0;
#ifdef __vita__
    if (!g_mach_mtx_init) {
        sceKernelCreateLwMutex(&g_mach_mtx, "dust_mach", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
        g_mach_mtx_init = 1;
    }
#endif
    dust_mach_gc_register_current_thread(NULL, 0);
    g_mach_gc_initialized = 1;
    DUST_LOGI("Mach/GC shim initialized (16 KB-unit / 64 KB-aligned RWX VM arena + thread registry)");
    return 0;
}

static const dust_sym_t g_mach_gc_syms[] = {
    { "_OSAtomicAdd32",              (void *)shim_OSAtomicAdd32 },
    { "_OSAtomicAdd32Barrier",       (void *)shim_OSAtomicAdd32Barrier },
    { "_clock_get_time",             (void *)shim_clock_get_time },
    { "_clock_sleep",                (void *)shim_clock_sleep },
    { "_dispatch_async",             (void *)shim_dispatch_async },
    { "_getrlimit",                  (void *)shim_getrlimit },
    { "_getrusage",                  (void *)shim_getrusage },
    { "_host_get_clock_service",     (void *)shim_host_get_clock_service },
    { "_mach_absolute_time",         (void *)shim_mach_absolute_time },
    { "_mach_host_self",             (void *)shim_mach_host_self },
    { "_mach_port_deallocate",       (void *)shim_mach_port_deallocate },
    { "_mach_task_self_",            (void *)&g_mach_task_self },
    { "_mach_thread_self",           (void *)shim_mach_thread_self },
    { "_mach_timebase_info",         (void *)shim_mach_timebase_info },
    { "_madvise",                    (void *)shim_madvise },
    { "_mmap",                       (void *)shim_mmap },
    { "_mprotect",                   (void *)shim_mprotect },
    { "_munmap",                     (void *)shim_munmap },
    { "_pthread_attr_destroy",       (void *)shim_pthread_attr_destroy },
    { "_pthread_attr_getstacksize",  (void *)shim_pthread_attr_getstacksize },
    { "_pthread_attr_init",          (void *)shim_pthread_attr_init },
    { "_pthread_attr_setstacksize",  (void *)shim_pthread_attr_setstacksize },
    { "_pthread_cond_broadcast",     (void *)shim_pthread_cond_broadcast },
    { "_pthread_cond_destroy",       (void *)shim_pthread_cond_destroy },
    { "_pthread_cond_init",          (void *)shim_pthread_cond_init },
    { "_pthread_cond_signal",        (void *)shim_pthread_cond_signal },
    { "_pthread_cond_timedwait",     (void *)shim_pthread_cond_timedwait },
    { "_pthread_cond_wait",          (void *)shim_pthread_cond_wait },
    { "_pthread_create",             (void *)shim_pthread_create },
    { "_pthread_equal",              (void *)shim_pthread_equal },
    { "_pthread_exit",               (void *)shim_pthread_exit },
    { "_pthread_get_stackaddr_np",   (void *)shim_pthread_get_stackaddr_np },
    { "_pthread_get_stacksize_np",   (void *)shim_pthread_get_stacksize_np },
    { "_pthread_getname_np",         (void *)shim_pthread_getname_np },
    { "_pthread_getschedparam",      (void *)shim_pthread_getschedparam },
    { "_pthread_getspecific",        (void *)shim_pthread_getspecific },
    { "_pthread_join",               (void *)shim_pthread_join },
    { "_pthread_key_create",         (void *)shim_pthread_key_create },
    { "_pthread_key_delete",         (void *)shim_pthread_key_delete },
    { "_pthread_kill",               (void *)shim_pthread_kill },
    { "_pthread_mutex_destroy",      (void *)shim_pthread_mutex_destroy },
    { "_pthread_mutex_init",         (void *)shim_pthread_mutex_init },
    { "_pthread_mutex_lock",         (void *)shim_pthread_mutex_lock },
    { "_pthread_mutex_trylock",      (void *)shim_pthread_mutex_trylock },
    { "_pthread_mutex_unlock",       (void *)shim_pthread_mutex_unlock },
    { "_pthread_mutexattr_destroy",  (void *)shim_pthread_mutexattr_destroy },
    { "_pthread_mutexattr_init",     (void *)shim_pthread_mutexattr_init },
    { "_pthread_mutexattr_settype",  (void *)shim_pthread_mutexattr_settype },
    { "_pthread_self",               (void *)shim_pthread_self },
    { "_pthread_setname_np",         (void *)shim_pthread_setname_np },
    { "_pthread_setschedparam",      (void *)shim_pthread_setschedparam },
    { "_pthread_setspecific",        (void *)shim_pthread_setspecific },
    { "_sched_get_priority_max",     (void *)shim_sched_get_priority_max },
    { "_sched_get_priority_min",     (void *)shim_sched_get_priority_min },
    { "_sched_yield",                (void *)shim_sched_yield },
    { "_semaphore_create",           (void *)shim_semaphore_create },
    { "_semaphore_destroy",          (void *)shim_semaphore_destroy },
    { "_semaphore_signal",           (void *)shim_semaphore_signal },
    { "_semaphore_timedwait",        (void *)shim_semaphore_timedwait },
    { "_semaphore_wait",             (void *)shim_semaphore_wait },
    { "_sigaction",                  (void *)shim_sigaction },
    { "_signal",                     (void *)shim_signal },
    { "_sigprocmask",                (void *)shim_sigprocmask },
    { "_task_for_pid",               (void *)shim_task_for_pid },
    { "_task_info",                  (void *)shim_task_info },
    { "_task_threads",               (void *)shim_task_threads },
    { "_thread_abort",               (void *)shim_thread_abort },
    { "_thread_abort_safely",        (void *)shim_thread_abort_safely },
    { "_thread_get_state",           (void *)shim_thread_get_state },
    { "_thread_info",                (void *)shim_thread_info },
    { "_thread_resume",              (void *)shim_thread_resume },
    { "_thread_set_state",           (void *)shim_thread_set_state },
    { "_thread_suspend",             (void *)shim_thread_suspend },
    { "_vm_allocate",                (void *)shim_vm_allocate },
    { "_vm_deallocate",              (void *)shim_vm_deallocate },
    { "_vm_remap",                   (void *)shim_vm_remap },
};

const dust_sym_t *dust_get_mach_gc_symbols(size_t *count) {
    if (count) *count = sizeof(g_mach_gc_syms) / sizeof(g_mach_gc_syms[0]);
    return g_mach_gc_syms;
}
