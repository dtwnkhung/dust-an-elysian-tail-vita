/*
 * dyld_resolver.c — Symbol hash table, dlsym() lookup, and ARMv7 unresolved stub pool
 */
#include "loader/dyld_resolver.h"
#include "loader/abi_bridge.h"
#include "dust_sym.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <psp2/kernel/sysmem.h>
#include <kubridge.h>
extern void dust_sp_align_trampoline(void);
#endif

#define SYM_TABLE_CAP       4096u   /* must be power of two */
#define SYM_TABLE_MASK      (SYM_TABLE_CAP - 1u)
#define MAX_UNRESOLVED      2048u
#define STUB_SIZE_BYTES     16u
#define STUB_POOL_SIZE      (64u * 1024u) /* 4096 stubs * 16 bytes */

typedef struct {
    const char *name;
    void       *addr;
} sym_slot_t;

typedef struct {
    char      *name;
    void      *trampoline;
    uint32_t   call_count;
} unresolved_entry_t;

static sym_slot_t         g_sym_table[SYM_TABLE_CAP];
static size_t             g_sym_count = 0;

static unresolved_entry_t g_unresolved[MAX_UNRESOLVED];
static size_t             g_unresolved_count = 0;

static uint8_t           *g_stub_pool = NULL;
static size_t             g_stub_pool_used = 0;
#ifdef __vita__
static SceUID             g_stub_memblock = -1;
#endif

static uint32_t fnv1a_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) {
        h ^= (uint8_t)(*s++);
        h *= 16777619u;
    }
    return h;
}

#ifdef __vita__
/*
 * Invoked directly by each 16-byte ARMv7 stub trampoline with r0 = unresolved_entry_t *.
 * Because the trampoline uses `ldr pc, [pc, #0]`, `lr` is still the caller's return
 * address, so returning 0 here returns cleanly to the Mach-O caller.
 */
static intptr_t DUST_SOFTFP dust_unresolved_stub_handler(unresolved_entry_t *entry) {
    if (entry) {
        entry->call_count++;
        if (entry->call_count <= 3 || (entry->call_count & (entry->call_count - 1u)) == 0) {
            dust_log("[dyld] UNRESOLVED symbol called (#%u): %s\n",
                     (unsigned)entry->call_count,
                     entry->name ? entry->name : "(null)");
        }
    }
    return 0;
}
#endif

static int init_stub_pool(void) {
#ifdef __vita__
    if (g_stub_pool) return 0;

    g_stub_memblock = sceKernelAllocMemBlock("dust_stubs",
                                             SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                             STUB_POOL_SIZE, NULL);
    if (g_stub_memblock < 0) {
        SceKernelAllocMemBlockKernelOpt opt;
        memset(&opt, 0, sizeof(opt));
        opt.size = sizeof(opt);
        g_stub_memblock = kuKernelAllocMemBlock("dust_stubs",
                                                SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                                STUB_POOL_SIZE, &opt);
    }
    if (g_stub_memblock < 0) {
        dust_log("[dyld] ERROR: failed to alloc stub pool: 0x%08x\n", (unsigned)g_stub_memblock);
        return -1;
    }

    void *base = NULL;
    if (sceKernelGetMemBlockBase(g_stub_memblock, &base) < 0 || !base) {
        sceKernelFreeMemBlock(g_stub_memblock);
        g_stub_memblock = -1;
        return -2;
    }

    int rc = kuKernelMemProtect(base, STUB_POOL_SIZE,
                                KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE | KU_KERNEL_PROT_EXEC);
    if (rc < 0) {
        dust_log("[dyld] ERROR: kuKernelMemProtect on stub pool failed: 0x%08x\n", (unsigned)rc);
        sceKernelFreeMemBlock(g_stub_memblock);
        g_stub_memblock = -1;
        return -3;
    }

    memset(base, 0, STUB_POOL_SIZE);
    g_stub_pool = (uint8_t *)base;
    g_stub_pool_used = 0;
#else
    g_stub_pool = NULL;
    g_stub_pool_used = 0;
#endif
    return 0;
}

#ifdef __vita__
static int should_wrap_sp_align(const char *name, void *addr) {
    uintptr_t a = (uintptr_t)addr;
    /* Only wrap Thumb-2 host C functions in dust_vita .text (bit 0 set).
     * Never wrap data pointers (even), guest Mach-O exports (>= 0x82000000),
     * or setjmp/longjmp which snapshot/restore caller SP directly. */
    if ((a & 1u) == 0 || a < 0x81000000u || a >= 0x81100000u) return 0;
    if (name && (strstr(name, "setjmp") || strstr(name, "longjmp"))) return 0;
    return 1;
}

static void *wrap_sp_align_stub(const char *name, void *addr) {
    if (!g_stub_pool || !should_wrap_sp_align(name, addr)) return addr;
    if ((g_stub_pool_used + STUB_SIZE_BYTES) > STUB_POOL_SIZE) return addr;
    uint32_t *code = (uint32_t *)(g_stub_pool + g_stub_pool_used);
    g_stub_pool_used += STUB_SIZE_BYTES;
    /* ARMv7 16-byte SP-alignment wrapper:
     *   +0x0: ldr r12, [pc, #0]  -> code[2] (target fn, Thumb bit intact)
     *   +0x4: ldr pc,  [pc, #0]  -> code[3] (&dust_sp_align_trampoline)
     *   +0x8: target fn
     *   +0xC: &dust_sp_align_trampoline */
    code[0] = 0xe59fc000u;
    code[1] = 0xe59ff000u;
    code[2] = (uint32_t)(uintptr_t)addr;
    code[3] = (uint32_t)(uintptr_t)&dust_sp_align_trampoline;
    return (void *)code;
}
#endif

int dust_resolver_register(const char *name, void *addr) {
    if (!name || !name[0]) return -1;
#ifdef __vita__
    if (addr) addr = wrap_sp_align_stub(name, addr);
#endif
    uint32_t idx = fnv1a_hash(name) & SYM_TABLE_MASK;
    for (uint32_t probe = 0; probe < SYM_TABLE_CAP; probe++) {
        uint32_t slot = (idx + probe) & SYM_TABLE_MASK;
        if (!g_sym_table[slot].name) {
            g_sym_table[slot].name = name;
            g_sym_table[slot].addr = addr;
            g_sym_count++;
            return 0;
        }
        if (strcmp(g_sym_table[slot].name, name) == 0) {
            if (addr) {
                g_sym_table[slot].addr = addr;
            }
            return 0;
        }
    }
    dust_log("[dyld] ERROR: symbol table full (%u)\n", (unsigned)SYM_TABLE_CAP);
    return -2;
}

int dust_resolver_register_table(const void *syms_ptr, size_t count) {
    const dust_sym_t *syms = (const dust_sym_t *)syms_ptr;
    if (!syms || count == 0) return 0;
    for (size_t i = 0; i < count; i++) {
        if (syms[i].name && syms[i].addr) {
            int rc = dust_resolver_register(syms[i].name, syms[i].addr);
            if (rc < 0) return rc;
        }
    }
    return 0;
}

static void *lookup_exact(const char *name) {
    if (!name || !name[0]) return NULL;
    uint32_t idx = fnv1a_hash(name) & SYM_TABLE_MASK;
    for (uint32_t probe = 0; probe < SYM_TABLE_CAP; probe++) {
        uint32_t slot = (idx + probe) & SYM_TABLE_MASK;
        if (!g_sym_table[slot].name) {
            return NULL;
        }
        if (strcmp(g_sym_table[slot].name, name) == 0) {
            return g_sym_table[slot].addr;
        }
    }
    return NULL;
}

int dust_resolver_init(void) {
    memset(g_sym_table, 0, sizeof(g_sym_table));
    g_sym_count = 0;
    g_unresolved_count = 0;

    if (init_stub_pool() < 0) {
        return -1;
    }

#ifndef DUST_HOST_TEST
    /* Register ARMv7 softfp ObjC msgSend trampolines first */
    dust_resolver_register("_objc_msgSend",             (void *)&dust_objc_msgSend);
    dust_resolver_register("_objc_msgSendSuper",        (void *)&dust_objc_msgSendSuper);
    dust_resolver_register("_objc_msgSendSuper2",       (void *)&dust_objc_msgSendSuper2);
    dust_resolver_register("_objc_msgSend_stret",       (void *)&dust_objc_msgSend_stret);
    dust_resolver_register("_objc_msgSendSuper_stret",  (void *)&dust_objc_msgSendSuper_stret);
    dust_resolver_register("_objc_msgSendSuper2_stret", (void *)&dust_objc_msgSendSuper2_stret);

    /* Collect all 10 subsystem symbol tables declared in dust_sym.h */
    size_t count = 0;
    const dust_sym_t *tbl = NULL;

    tbl = dust_get_objc_symbols(&count);       dust_resolver_register_table(tbl, count);
    tbl = dust_get_foundation_symbols(&count); dust_resolver_register_table(tbl, count);
    tbl = dust_get_uikit_symbols(&count);      dust_resolver_register_table(tbl, count);
    tbl = dust_get_mach_gc_symbols(&count);    dust_resolver_register_table(tbl, count);
    tbl = dust_get_posix_symbols(&count);      dust_resolver_register_table(tbl, count);
    tbl = dust_get_crypto_symbols(&count);     dust_resolver_register_table(tbl, count);
    tbl = dust_get_gles2_symbols(&count);      dust_resolver_register_table(tbl, count);
    tbl = dust_get_openal_symbols(&count);     dust_resolver_register_table(tbl, count);
    tbl = dust_get_input_symbols(&count);      dust_resolver_register_table(tbl, count);
    tbl = dust_get_video_symbols(&count);      dust_resolver_register_table(tbl, count);

    dust_log("[dyld] Registered %lu symbols across all subsystems\n", (unsigned long)g_sym_count);
#endif
    return 0;
}

void dust_resolver_shutdown(void) {
    for (size_t i = 0; i < g_unresolved_count; i++) {
        free(g_unresolved[i].name);
        g_unresolved[i].name = NULL;
        g_unresolved[i].trampoline = NULL;
    }
    g_unresolved_count = 0;

#ifdef __vita__
    if (g_stub_memblock >= 0) {
        sceKernelFreeMemBlock(g_stub_memblock);
        g_stub_memblock = -1;
    }
#endif
    g_stub_pool = NULL;
    g_stub_pool_used = 0;
    memset(g_sym_table, 0, sizeof(g_sym_table));
    g_sym_count = 0;
}

static void *get_or_create_stub(const char *sym_name) {
    /* Deduplicate unresolved symbols */
    for (size_t i = 0; i < g_unresolved_count; i++) {
        if (g_unresolved[i].name && strcmp(g_unresolved[i].name, sym_name) == 0) {
            return g_unresolved[i].trampoline;
        }
    }

    if (g_unresolved_count >= MAX_UNRESOLVED) {
        return NULL;
    }

    size_t idx = g_unresolved_count++;
    unresolved_entry_t *entry = &g_unresolved[idx];
    size_t len = strlen(sym_name);
    entry->name = (char *)malloc(len + 1);
    if (entry->name) {
        memcpy(entry->name, sym_name, len + 1);
    }
    entry->call_count = 0;

#ifdef __vita__
    if (g_stub_pool && (g_stub_pool_used + STUB_SIZE_BYTES) <= STUB_POOL_SIZE) {
        uint32_t *code = (uint32_t *)(g_stub_pool + g_stub_pool_used);
        g_stub_pool_used += STUB_SIZE_BYTES;

        /*
         * ARMv7 trampoline (16 bytes):
         *   +0x0: ldr r0, [pc, #0]   -> loads word at +0x8 (entry ptr)
         *   +0x4: ldr pc, [pc, #0]   -> loads word at +0xC (handler addr)
         *   +0x8: entry ptr
         *   +0xC: &dust_unresolved_stub_handler
         */
        code[0] = 0xe59f0000u;
        code[1] = 0xe59ff000u;
        code[2] = (uint32_t)(uintptr_t)entry;
        code[3] = (uint32_t)(uintptr_t)&dust_unresolved_stub_handler;

        entry->trampoline = (void *)code;
    } else {
        entry->trampoline = (void *)&dust_unresolved_stub_handler;
    }
#else
    /* Host unit test synthetic address */
    entry->trampoline = (void *)(uintptr_t)(0xDEAD0000u + (uint32_t)(idx * STUB_SIZE_BYTES));
#endif

    return entry->trampoline;
}

void *dust_resolver_lookup(const char *sym_name, int *is_stub_out) {
    if (is_stub_out) *is_stub_out = 0;
    if (!sym_name) return NULL;

    void *addr = lookup_exact(sym_name);
    if (addr) {
        return addr;
    }

    if (is_stub_out) *is_stub_out = 1;
    return get_or_create_stub(sym_name);
}

void dust_resolver_flush_stubs(void) {
#ifdef __vita__
    if (g_stub_pool && g_stub_pool_used > 0) {
        kuKernelFlushCaches(g_stub_pool, g_stub_pool_used);
    }
#endif
}

void *dust_dlsym_lookup(const char *name) {
    if (!name || !name[0]) return NULL;

    void *addr = lookup_exact(name);
    if (addr) return addr;

    /* Mach-O symbol names have a leading '_', while dlsym() callers omit it */
    if (name[0] != '_') {
        char buf[256];
        size_t len = strlen(name);
        if (len + 2 <= sizeof(buf)) {
            buf[0] = '_';
            memcpy(buf + 1, name, len + 1);
            addr = lookup_exact(buf);
            if (addr) return addr;
        }
    }
    return NULL;
}

size_t dust_resolver_registered_count(void) {
    return g_sym_count;
}

size_t dust_resolver_unresolved_count(void) {
    return g_unresolved_count;
}

const char *dust_resolver_unresolved_name(size_t index) {
    if (index >= g_unresolved_count) return NULL;
    return g_unresolved[index].name;
}
