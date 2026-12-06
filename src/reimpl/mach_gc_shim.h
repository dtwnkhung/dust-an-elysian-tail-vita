#ifndef DUST_MACH_GC_SHIM_H
#define DUST_MACH_GC_SHIM_H

#include <stddef.h>
#include <stdint.h>
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize 64 KB-aligned VM arena and thread registry (declared in dust_sym.h) */
int dust_mach_gc_init(void);

/* Register the calling thread (e.g. main game thread) in the GC thread registry */
void dust_mach_gc_register_current_thread(void *stack_base, size_t stack_size);

/* Cooperative SGen GC Stop-The-World safepoints */
extern volatile int g_dust_gc_stw_pending;

void dust_mach_gc_record_sp(uintptr_t sp);
void dust_mach_gc_wait_if_suspended(void);
void *dust_mach_gc_enter_blocking(uintptr_t sp);
void dust_mach_gc_leave_blocking(void *token);
void dust_mach_gc_safepoint_slow(void);

static inline void dust_mach_gc_poll_safepoint(void) {
    if (__builtin_expect(__atomic_load_n(&g_dust_gc_stw_pending, __ATOMIC_RELAXED) != 0, 0)) {
        dust_mach_gc_safepoint_slow();
    }
}

#ifdef __cplusplus
}
#endif

#endif /* DUST_MACH_GC_SHIM_H */
