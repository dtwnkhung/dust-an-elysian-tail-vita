#ifndef DUST_POSIX_DARWIN_H
#define DUST_POSIX_DARWIN_H

#include <stddef.h>
#include <stdint.h>
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize POSIX path redirection and voice.pak VFS (declared in dust_sym.h) */
int dust_posix_init(const char *data_root, const char *save_root);

/* Translate an iOS/game path to a Vita/host path */
void dust_posix_translate_path(const char *in_path, char *out_path, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* DUST_POSIX_DARWIN_H */
