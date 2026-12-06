#ifndef DUST_DYLD_RESOLVER_H
#define DUST_DYLD_RESOLVER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize symbol hash table from all dust_get_*_symbols() tables. */
int dust_resolver_init(void);

/* Shut down resolver and free any stub pool memory. */
void dust_resolver_shutdown(void);

/* Register an individual symbol (Mach-O name with leading '_', e.g. "_foo"). */
int dust_resolver_register(const char *name, void *addr);

/* Register an array of dust_sym_t entries. */
int dust_resolver_register_table(const void *syms, size_t count);

/*
 * Resolve a Mach-O symbol name (e.g. "_glClear").
 * If unresolved, allocates/returns a unique logged stub trampoline and sets
 * *is_stub_out = 1 (if non-NULL).
 */
void *dust_resolver_lookup(const char *sym_name, int *is_stub_out);

/*
 * Flush I/D caches on the unresolved-symbol stub pool (call after binding).
 */
void dust_resolver_flush_stubs(void);

/*
 * Lookup for dlsym() — checks both `name` verbatim and `"_" + name`.
 * Returns NULL if not found (does NOT synthesize a stub).
 */
void *dust_dlsym_lookup(const char *name);

/* Diagnostics */
size_t dust_resolver_registered_count(void);
size_t dust_resolver_unresolved_count(void);
const char *dust_resolver_unresolved_name(size_t index);

#ifdef __cplusplus
}
#endif

#endif /* DUST_DYLD_RESOLVER_H */
