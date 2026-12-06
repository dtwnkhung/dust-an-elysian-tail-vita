#ifndef DUST_SYM_H
#define DUST_SYM_H

#include <stddef.h>
#include <stdint.h>

#if defined(__vita__) || (defined(__arm__) && !defined(__APPLE__))
#define DUST_SOFTFP __attribute__((pcs("aapcs")))
#else
#define DUST_SOFTFP
#endif

typedef struct {
    const char *name;   /* Mach-O symbol name WITH leading underscore, e.g. "_glClear" */
    void *addr;
} dust_sym_t;

/* Subsystem symbol tables */
const dust_sym_t *dust_get_objc_symbols(size_t *count);
const dust_sym_t *dust_get_foundation_symbols(size_t *count);
const dust_sym_t *dust_get_uikit_symbols(size_t *count);
const dust_sym_t *dust_get_mach_gc_symbols(size_t *count);
const dust_sym_t *dust_get_posix_symbols(size_t *count);
const dust_sym_t *dust_get_crypto_symbols(size_t *count);
const dust_sym_t *dust_get_gles2_symbols(size_t *count);
const dust_sym_t *dust_get_openal_symbols(size_t *count);
const dust_sym_t *dust_get_input_symbols(size_t *count);
const dust_sym_t *dust_get_video_symbols(size_t *count);

/* Subsystem lifecycle hooks */
void dust_log(const char *fmt, ...);
int  dust_gles2_init(void);
void dust_gles2_swap_buffers(void);
int  dust_openal_init(void);
void dust_openal_shutdown(void);
int  dust_input_init(void);
void dust_input_poll(void);
int  dust_video_init(void);
void dust_video_shutdown(void);
int  dust_objc_init(void);
int  dust_mach_gc_init(void);
int  dust_posix_init(const char *data_root, const char *save_root);

#endif /* DUST_SYM_H */
