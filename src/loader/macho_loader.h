#ifndef DUST_MACHO_LOADER_H
#define DUST_MACHO_LOADER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DUST_MACHO_MAX_SEGMENTS 16
#define DUST_MACHO_MAX_SECTIONS 64

typedef struct {
    char     segname[17];
    uint32_t vmaddr;
    uint32_t vmsize;
    uint32_t fileoff;
    uint32_t filesize;
    uint32_t maxprot;
    uint32_t initprot;
    uint32_t nsects;
    uint32_t flags;
    int      mapped;       /* 1 if mapped into the contiguous RWX image */
} dust_macho_segment_t;

typedef struct {
    char     sectname[17];
    char     segname[17];
    uint32_t addr;         /* original Mach-O vmaddr */
    uint32_t size;
    uint32_t offset;       /* file offset within slice */
    uint32_t flags;
    void    *runtime_addr; /* relocated address in memory (NULL if unmapped) */
} dust_macho_section_t;

typedef struct {
    void     *base;            /* allocated RWX base for mapped segments */
    size_t    alloc_size;      /* total allocated bytes */
    int32_t   memblock_id;     /* SceUID on Vita, -1 on host */
    uintptr_t slide;           /* (uintptr_t)base - text_vmaddr */

    uint32_t  slice_offset;    /* offset of armv7 slice inside fat binary (0 if thin) */
    uint32_t  slice_size;

    uint32_t  text_vmaddr;
    uint32_t  text_vmsize;
    uint32_t  data_vmaddr;
    uint32_t  data_vmsize;

    uint32_t  entryoff;        /* LC_MAIN entryoff (relative to __TEXT) */
    void     *entry_addr;      /* runtime address of LC_MAIN (preserves Thumb bit) */

    uint32_t  rebase_off;
    uint32_t  rebase_size;
    uint32_t  bind_off;
    uint32_t  bind_size;
    uint32_t  weak_bind_off;
    uint32_t  weak_bind_size;
    uint32_t  lazy_bind_off;
    uint32_t  lazy_bind_size;

    dust_macho_segment_t segments[DUST_MACHO_MAX_SEGMENTS];
    int                  num_segments;

    dust_macho_section_t sections[DUST_MACHO_MAX_SECTIONS];
    int                  num_sections;

    /* Relocation telemetry */
    uint32_t  rebase_count;
    uint32_t  bind_count;
    uint32_t  lazy_bind_count;
    uint32_t  unresolved_bind_count;
    uint32_t  mod_init_count;
} dust_macho_t;

/*
 * Load a 32-bit ARMv7 Mach-O binary (thin or fat/universal).
 * Allocates contiguous RWX memory, maps __TEXT/__DATA, zero-fills __bss,
 * executes LC_DYLD_INFO_ONLY rebase + bind + lazy_bind, and flushes caches.
 * Returns 0 on success, negative error code on failure.
 */
int dust_macho_load(const char *path, dust_macho_t *out_img);

/*
 * Run all function pointers in __DATA,__mod_init_func.
 * Returns number of constructors executed, or negative on error.
 */
int dust_macho_run_initializers(const dust_macho_t *img);

/*
 * Look up a loaded section by segment & section name (e.g. "__DATA", "__objc_classlist").
 * Returns 0 on success, -1 if not found.
 */
int dust_macho_get_section(const dust_macho_t *img,
                           const char *segname,
                           const char *sectname,
                           void **addr_out,
                           uint32_t *size_out);

/* Free memory allocated for a loaded Mach-O image. */
void dust_macho_unload(dust_macho_t *img);

#ifdef __cplusplus
}
#endif

#endif /* DUST_MACHO_LOADER_H */
