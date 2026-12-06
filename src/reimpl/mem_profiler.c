/*
 * mem_profiler.c — Lightweight PS Vita & host memory profiler for Dust: AET.
 */
#include "reimpl/mem_profiler.h"
#include "dust_sym.h"

#include <stdio.h>
#include <string.h>

#ifdef __vita__
#include <malloc.h>
#include <vitaGL.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#endif

static dust_mem_stats_t g_stats;
static uint32_t g_frame_counter   = 0;
static uint64_t g_last_swap_us    = 0;
static uint64_t g_win_start_us    = 0;
static uint32_t g_win_frames      = 0;
static uint32_t g_win_max_us      = 0;
static uint32_t g_log_max_us      = 0;
static uint64_t g_win_draws_sum   = 0;

/* Per-frame stall attribution accumulators (reset on every swap) */
static volatile uint32_t g_pf_io_us       = 0;
static volatile uint32_t g_pf_io_bytes    = 0;
static volatile uint32_t g_pf_io_opens    = 0;
static volatile uint32_t g_pf_tex_us      = 0;
static volatile uint32_t g_pf_tex_ds_us   = 0;
static volatile uint32_t g_pf_tex_cnt     = 0;
static volatile uint32_t g_pf_sh_us       = 0;
static volatile uint32_t g_pf_al_us       = 0;
static volatile uint32_t g_pf_al_bytes    = 0;
static volatile uint32_t g_pf_al_cnt      = 0;
static volatile uint32_t g_pf_gc_us       = 0;
static volatile uint32_t g_pf_gc_cnt      = 0;
static volatile uint32_t g_pf_vm_us       = 0;
static volatile uint32_t g_pf_vm_bytes    = 0;
static char              g_pf_last_file[64];

uint64_t dust_prof_now_us(void) {
#ifdef __vita__
    return sceKernelGetProcessTimeWide();
#else
    return 0;
#endif
}

void dust_prof_note_open(const char *path, uint32_t us) {
    __atomic_add_fetch(&g_pf_io_us, us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pf_io_opens, 1u, __ATOMIC_RELAXED);
    if (path && path[0]) {
        const char *slash = strrchr(path, '/');
        const char *base = slash ? (slash + 1) : path;
        size_t i = 0;
        for (; i < sizeof(g_pf_last_file) - 1 && base[i]; i++) {
            g_pf_last_file[i] = base[i];
        }
        g_pf_last_file[i] = '\0';
    }
}

void dust_prof_add_io(uint32_t us, uint32_t bytes) {
    __atomic_add_fetch(&g_pf_io_us, us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pf_io_bytes, bytes, __ATOMIC_RELAXED);
}

void dust_prof_add_tex(uint32_t total_us, uint32_t downscale_us) {
    __atomic_add_fetch(&g_pf_tex_us, total_us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pf_tex_ds_us, downscale_us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pf_tex_cnt, 1u, __ATOMIC_RELAXED);
}

void dust_prof_add_shader(uint32_t us) {
    __atomic_add_fetch(&g_pf_sh_us, us, __ATOMIC_RELAXED);
}

void dust_prof_add_al(uint32_t us, uint32_t bytes) {
    __atomic_add_fetch(&g_pf_al_us, us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pf_al_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pf_al_cnt, 1u, __ATOMIC_RELAXED);
}

void dust_prof_add_gc_stw(uint32_t us) {
    __atomic_add_fetch(&g_pf_gc_us, us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pf_gc_cnt, 1u, __ATOMIC_RELAXED);
}

void dust_prof_add_vm_alloc(uint32_t us, uint32_t bytes) {
    __atomic_add_fetch(&g_pf_vm_us, us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pf_vm_bytes, bytes, __ATOMIC_RELAXED);
}

void dust_mem_profiler_init(void) {
    memset(&g_stats, 0, sizeof(g_stats));
    strncpy(g_stats.current_map, "boot", sizeof(g_stats.current_map) - 1);
    g_frame_counter = 0;
    g_last_swap_us  = 0;
    g_win_start_us  = 0;
    g_win_frames    = 0;
    g_win_max_us    = 0;
    g_log_max_us    = 0;
    g_win_draws_sum = 0;
    g_pf_last_file[0] = '\0';
}

void dust_mem_set_current_map(const char *map_name) {
    if (!map_name || !map_name[0]) return;
    if (strncmp(g_stats.current_map, map_name, sizeof(g_stats.current_map) - 1) != 0) {
        strncpy(g_stats.current_map, map_name, sizeof(g_stats.current_map) - 1);
        g_stats.current_map[sizeof(g_stats.current_map) - 1] = '\0';
        dust_log("[STAGE] Map loaded: %s (frame=%u)\n", g_stats.current_map, (unsigned)g_frame_counter);
        dust_mem_log_snapshot("stage");
    }
}

uint32_t dust_mem_get_frame_count(void) {
    return g_frame_counter;
}

void dust_mem_report_gc_arena(uint64_t total, uint64_t used, uint64_t peak,
                              uint64_t fallback_used, uint32_t fallback_blocks) {
    g_stats.gc_arena_total     = total;
    g_stats.gc_arena_used      = used;
    g_stats.gc_arena_peak      = peak;
    g_stats.gc_fallback_used   = fallback_used;
    g_stats.gc_fallback_blocks = fallback_blocks;
}

void dust_mem_report_openal(uint64_t total, uint64_t used, uint64_t peak,
                            uint32_t active_buffers) {
    g_stats.al_pool_total     = total;
    g_stats.al_pool_used      = used;
    g_stats.al_pool_peak      = peak;
    g_stats.al_active_buffers = active_buffers;
}

void dust_mem_report_gl_tex(uint64_t bytes, uint64_t peak, uint32_t count) {
    g_stats.gl_tex_bytes = bytes;
    g_stats.gl_tex_peak  = peak;
    g_stats.gl_tex_count = count;
}

void dust_mem_report_objc_ar_pages(int32_t delta) {
    int64_t next = (int64_t)g_stats.objc_ar_pages + (int64_t)delta;
    g_stats.objc_ar_pages = (next > 0) ? (uint32_t)next : 0u;
}

void dust_mem_get_stats(dust_mem_stats_t *out) {
    if (!out) return;
    *out = g_stats;
#ifdef __vita__
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) >= 0) {
        out->free_lpddr   = (info.size_user    > 0) ? (uint64_t)info.size_user    : 0u;
        out->free_cdram   = (info.size_cdram   > 0) ? (uint64_t)info.size_cdram   : 0u;
        out->free_phycont = (info.size_phycont > 0) ? (uint64_t)info.size_phycont : 0u;
    }
    struct mallinfo mi = mallinfo();
    out->newlib_used = (mi.uordblks > 0) ? (uint64_t)mi.uordblks : 0u;
    out->vgl_vram_free = (uint64_t)vglMemFree(VGL_MEM_VRAM);
    out->vgl_ram_free  = (uint64_t)vglMemFree(VGL_MEM_RAM);
#endif
    out->frame_count = g_frame_counter;
}

void dust_mem_log_snapshot(const char *tag) {
    dust_mem_stats_t s;
    dust_mem_get_stats(&s);
    const double MB = 1024.0 * 1024.0;
    dust_log("[MEM][%s] f=%u map=%s fps=%.1f(avg=%.1fms max=%.1fms dc=%u) "
             "free(LPDDR=%.2fM vVRAM=%.2fM vRAM=%.2fM PHY=%.2fM) "
             "newlib=%.2fM gc=%.2f/%.2fM(pk=%.2fM fb=%u/%.2fM) "
             "al=%.2f/%.2fM(pk=%.2fM n=%u) tex=%.2fM(pk=%.2fM n=%u) ar_pg=%u\n",
             tag ? tag : "snap",
             (unsigned)s.frame_count,
             s.current_map[0] ? s.current_map : "?",
             (double)s.fps_avg,
             (double)s.frame_ms_avg,
             (double)s.frame_ms_max,
             (unsigned)s.draws_avg,
             (double)s.free_lpddr / MB,
             (double)s.vgl_vram_free / MB,
             (double)s.vgl_ram_free / MB,
             (double)s.free_phycont / MB,
             (double)s.newlib_used / MB,
             (double)s.gc_arena_used / MB,
             (double)s.gc_arena_total / MB,
             (double)s.gc_arena_peak / MB,
             s.gc_fallback_blocks,
             (double)s.gc_fallback_used / MB,
             (double)s.al_pool_used / MB,
             (double)s.al_pool_total / MB,
             (double)s.al_pool_peak / MB,
             s.al_active_buffers,
             (double)s.gl_tex_bytes / MB,
             (double)s.gl_tex_peak / MB,
             s.gl_tex_count,
             s.objc_ar_pages);
}

static void write_heartbeat(void) {
#ifdef __vita__
    dust_mem_stats_t s;
    dust_mem_get_stats(&s);
    char buf[256];
    int len = snprintf(buf, sizeof(buf),
                       "frame=%u map=%s fps=%.1f avg_ms=%.1f max_ms=%.1f draws=%u "
                       "free_lpddr=%.2fM free_vvram=%.2fM gc=%.2fM al=%.2fM tex=%.2fM\n",
                       (unsigned)s.frame_count,
                       s.current_map[0] ? s.current_map : "?",
                       (double)s.fps_avg, (double)s.frame_ms_avg, (double)s.frame_ms_max,
                       (unsigned)s.draws_avg,
                       (double)s.free_lpddr / (1024.0 * 1024.0),
                       (double)s.vgl_vram_free / (1024.0 * 1024.0),
                       (double)s.gc_arena_used / (1024.0 * 1024.0),
                       (double)s.al_pool_used / (1024.0 * 1024.0),
                       (double)s.gl_tex_bytes / (1024.0 * 1024.0));
    if (len > 0) {
        SceUID fd = sceIoOpen("ux0:data/dust/heartbeat.txt",
                              SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) {
            sceIoWrite(fd, buf, (SceSize)len);
            sceIoClose(fd);
        }
    }
#endif
}

void dust_mem_on_frame_swap(uint32_t draw_calls) {
    g_frame_counter++;
    g_win_frames++;
    g_win_draws_sum += draw_calls;
#ifdef __vita__
    uint64_t now = sceKernelGetProcessTimeWide();
    uint64_t dt = 0;
    if (g_last_swap_us == 0) {
        g_last_swap_us = now;
        g_win_start_us = now;
    } else {
        dt = (now > g_last_swap_us) ? (now - g_last_swap_us) : 0u;
        if (dt > g_win_max_us && dt < 30000000u) {
            g_win_max_us = (uint32_t)dt;
        }
        if (dt > g_log_max_us && dt < 30000000u) {
            g_log_max_us = (uint32_t)dt;
        }
        g_last_swap_us = now;
    }
    uint32_t io_us    = __atomic_exchange_n(&g_pf_io_us,    0u, __ATOMIC_RELAXED);
    uint32_t io_bytes = __atomic_exchange_n(&g_pf_io_bytes, 0u, __ATOMIC_RELAXED);
    uint32_t io_opens = __atomic_exchange_n(&g_pf_io_opens, 0u, __ATOMIC_RELAXED);
    uint32_t tex_us   = __atomic_exchange_n(&g_pf_tex_us,   0u, __ATOMIC_RELAXED);
    uint32_t ds_us    = __atomic_exchange_n(&g_pf_tex_ds_us,0u, __ATOMIC_RELAXED);
    uint32_t tex_cnt  = __atomic_exchange_n(&g_pf_tex_cnt,  0u, __ATOMIC_RELAXED);
    uint32_t sh_us    = __atomic_exchange_n(&g_pf_sh_us,    0u, __ATOMIC_RELAXED);
    uint32_t al_us    = __atomic_exchange_n(&g_pf_al_us,    0u, __ATOMIC_RELAXED);
    uint32_t al_bytes = __atomic_exchange_n(&g_pf_al_bytes, 0u, __ATOMIC_RELAXED);
    uint32_t al_cnt   = __atomic_exchange_n(&g_pf_al_cnt,   0u, __ATOMIC_RELAXED);
    uint32_t gc_us    = __atomic_exchange_n(&g_pf_gc_us,    0u, __ATOMIC_RELAXED);
    uint32_t gc_cnt   = __atomic_exchange_n(&g_pf_gc_cnt,   0u, __ATOMIC_RELAXED);
    uint32_t vm_us    = __atomic_exchange_n(&g_pf_vm_us,    0u, __ATOMIC_RELAXED);
    uint32_t vm_bytes = __atomic_exchange_n(&g_pf_vm_bytes, 0u, __ATOMIC_RELAXED);
    if (dt >= 150000u && g_frame_counter > 5u) {
        dust_log("[STALL] f=%u map=%s dt=%.1fms (io=%.1fms/%uKB/%uo tex=%.1fms[ds=%.1fms]/%u sh=%.1fms al=%.1fms/%uKB/%u gc=%.1fms/%u vm=%.1fms/%uKB) file='%s' al_n=%u gc=%.1fM\n",
                 (unsigned)g_frame_counter,
                 g_stats.current_map[0] ? g_stats.current_map : "?",
                 (double)dt / 1000.0,
                 (double)io_us / 1000.0, (unsigned)(io_bytes / 1024u), (unsigned)io_opens,
                 (double)tex_us / 1000.0, (double)ds_us / 1000.0, (unsigned)tex_cnt,
                 (double)sh_us / 1000.0,
                 (double)al_us / 1000.0, (unsigned)(al_bytes / 1024u), (unsigned)al_cnt,
                 (double)gc_us / 1000.0, (unsigned)gc_cnt,
                 (double)vm_us / 1000.0, (unsigned)(vm_bytes / 1024u),
                 g_pf_last_file[0] ? g_pf_last_file : "-",
                 (unsigned)g_stats.al_active_buffers,
                 (double)g_stats.gc_arena_used / (1024.0 * 1024.0));
    }
    if (g_win_frames >= 60u) {
        uint64_t elapsed = (now > g_win_start_us) ? (now - g_win_start_us) : 1u;
        g_stats.fps_avg      = (float)((double)g_win_frames * 1000000.0 / (double)elapsed);
        g_stats.frame_ms_avg = (float)((double)elapsed / (double)g_win_frames / 1000.0);
        g_stats.frame_ms_max = (float)g_win_max_us / 1000.0f;
        g_stats.draws_avg    = (uint32_t)(g_win_draws_sum / g_win_frames);
        g_win_start_us       = now;
        g_win_frames         = 0;
        g_win_max_us         = 0;
        g_win_draws_sum      = 0;
        write_heartbeat();
    }
#endif
    /* Log every 300 frames (~5s at 60 FPS) with full 300-frame max retention */
    if ((g_frame_counter % 300u) == 0u) {
        float saved_max = g_stats.frame_ms_max;
        if ((float)g_log_max_us / 1000.0f > g_stats.frame_ms_max) {
            g_stats.frame_ms_max = (float)g_log_max_us / 1000.0f;
        }
        dust_mem_log_snapshot("periodic");
        g_stats.frame_ms_max = saved_max;
        g_log_max_us = 0;
    }
}
