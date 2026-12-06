#ifndef DUST_OPENAL_VITA_H
#define DUST_OPENAL_VITA_H

#include <stddef.h>
#include <stdint.h>
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

int  dust_openal_init(void);
void dust_openal_shutdown(void);
const dust_sym_t *dust_get_openal_symbols(size_t *count);

#ifdef __cplusplus
}
#endif

#endif /* DUST_OPENAL_VITA_H */
