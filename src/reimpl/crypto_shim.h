#ifndef DUST_CRYPTO_SHIM_H
#define DUST_CRYPTO_SHIM_H

#include <stddef.h>
#include <stdint.h>
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

const dust_sym_t *dust_get_crypto_symbols(size_t *count);

#ifdef __cplusplus
}
#endif

#endif /* DUST_CRYPTO_SHIM_H */
