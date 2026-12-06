#ifndef DUST_MEM_PROFILER_H
#define DUST_MEM_PROFILER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* System free memory (Vita: sceKernelGetFreeMemorySize) */
    uint64_t free_lpddr;
    uint64_t free_cdram;
    uint64_t free_phycont;

    /* Newlib heap (Vita: mallinfo().uordblks) */
    uint64_t newlib_used;

    /* Mono SGen GC 64 KB bitmap arena */
    uint64_t gc_arena_total;
    uint64_t gc_arena_used;
    uint64_t gc_arena_peak;
    uint64_t gc_fallback_used;
    uint32_t gc_fallback_blocks;

    /* Dedicated OpenAL PCM pool */
    uint64_t al_pool_total;
    uint64_t al_pool_used;
    uint64_t al_pool_peak;
    uint32_t al_active_buffers;

    /* VitaGL tracked texture VRAM */
    uint64_t gl_tex_bytes;
    uint64_t gl_tex_peak;
    uint32_t gl_tex_count;

    /* ObjC runtime live autorelease pages */
    uint32_t objc_ar_pages;

    /* VitaGL allocator free pools (VRAM & RAM) */
    uint64_t vgl_vram_free;
    uint64_t vgl_ram_free;

    /* Frame pacing & draw telemetry (updated once per swap) */
    uint32_t frame_count;
    float    fps_avg;
    float    frame_ms_avg;
    float    frame_ms_max;
    uint32_t draws_avg;
    char     current_map[64];
} dust_mem_stats_t;

void dust_mem_profiler_init(void);
void dust_mem_get_stats(dust_mem_stats_t *out);
void dust_mem_log_snapshot(const char *tag);
void dust_mem_on_frame_swap(uint32_t draw_calls);
void dust_mem_set_current_map(const char *map_name);
uint32_t dust_mem_get_frame_count(void);

/* Subsystem metric update hooks */
void dust_mem_report_gc_arena(uint64_t total, uint64_t used, uint64_t peak,
                              uint64_t fallback_used, uint32_t fallback_blocks);
void dust_mem_report_openal(uint64_t total, uint64_t used, uint64_t peak,
                            uint32_t active_buffers);
void dust_mem_report_gl_tex(uint64_t bytes, uint64_t peak, uint32_t count);
void dust_mem_report_objc_ar_pages(int32_t delta);

/* Lightweight per-frame stall attribution hooks */
uint64_t dust_prof_now_us(void);
void dust_prof_note_open(const char *path, uint32_t us);
void dust_prof_add_io(uint32_t us, uint32_t bytes);
void dust_prof_add_tex(uint32_t total_us, uint32_t downscale_us);
void dust_prof_add_shader(uint32_t us);
void dust_prof_add_al(uint32_t us, uint32_t bytes);
void dust_prof_add_gc_stw(uint32_t us);
void dust_prof_add_vm_alloc(uint32_t us, uint32_t bytes);

#ifdef __cplusplus
}
#endif

#endif /* DUST_MEM_PROFILER_H */
