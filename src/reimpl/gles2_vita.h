#ifndef DUST_GLES2_VITA_H
#define DUST_GLES2_VITA_H

#include <stddef.h>
#include <stdint.h>
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DUST_SCREEN_W 960
#define DUST_SCREEN_H 544

int  dust_gles2_init(void);
void dust_gles2_eagl_attach_screen_rbo(void);
void dust_gles2_swap_buffers(void);
void dust_gles2_request_screenshot(const char *path);
void dust_gles2_request_trace(void);
int  dust_gles2_is_initialized(void);
uint32_t dust_gles2_get_swap_count(void);
const dust_sym_t *dust_get_gles2_symbols(size_t *count);

#ifdef __cplusplus
}
#endif

#endif /* DUST_GLES2_VITA_H */
