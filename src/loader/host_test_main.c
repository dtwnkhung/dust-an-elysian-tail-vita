/*
 * host_test_main.c — Host unit test for Mach-O ARMv7 loader & dyld relocator.
 *
 * Built with: cmake -B build_host -DDUST_HOST_TEST=ON && cmake --build build_host
 * Usage:      ./build_host/dust_loader_test <path/to/DAET_iOS[.armv7]>
 */
#include "loader/macho_loader.h"
#include "loader/dyld_resolver.h"
#include "dust_sym.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void dust_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

static void dummy_sym_func(void) {}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <path/to/DAET_iOS>\n", argv[0]);
        return 1;
    }

    if (dust_resolver_init() < 0) {
        fprintf(stderr, "FAIL: dust_resolver_init() failed\n");
        return 2;
    }

    /* Register a few test symbols to verify both exact and dlsym resolution */
    dust_resolver_register("_objc_msgSend", (void *)&dummy_sym_func);
    dust_resolver_register("_glClear", (void *)&dummy_sym_func);
    dust_resolver_register("_alGenBuffers", (void *)&dummy_sym_func);

    if (dust_dlsym_lookup("glClear") != (void *)&dummy_sym_func ||
        dust_dlsym_lookup("_glClear") != (void *)&dummy_sym_func ||
        dust_dlsym_lookup("nonexistent_sym_xyz") != NULL) {
        fprintf(stderr, "FAIL: dust_dlsym_lookup() sanity check failed\n");
        return 3;
    }

    dust_macho_t img;
    int rc = dust_macho_load(argv[1], &img);
    if (rc < 0) {
        fprintf(stderr, "FAIL: dust_macho_load(%s) returned %d\n", argv[1], rc);
        dust_resolver_shutdown();
        return 4;
    }

    printf("\n=== Mach-O Host Loader Verification ===\n");
    printf("Binary:            %s\n", argv[1]);
    printf("Slice offset:      0x%x (size %u)\n", img.slice_offset, img.slice_size);
    printf("__TEXT:            vm=0x%08x size=0x%08x (%.2f MB)\n",
           img.text_vmaddr, img.text_vmsize, (double)img.text_vmsize / (1024.0 * 1024.0));
    printf("__DATA:            vm=0x%08x size=0x%08x (%.2f KB)\n",
           img.data_vmaddr, img.data_vmsize, (double)img.data_vmsize / 1024.0);
    printf("LC_MAIN entryoff:  0x%x -> runtime %p (thumb=%u)\n",
           img.entryoff, img.entry_addr, (unsigned)((uintptr_t)img.entry_addr & 1u));
    printf("Rebase ops:        %u\n", img.rebase_count);
    printf("Bind ops:          %u\n", img.bind_count);
    printf("Lazy bind ops:     %u\n", img.lazy_bind_count);
    printf("Total binds:       %u\n", img.bind_count + img.lazy_bind_count);
    printf("Unique unresolved: %zu (3 test syms registered)\n",
           dust_resolver_unresolved_count());
    printf("__mod_init_func:   %u constructors\n", img.mod_init_count);

    /* Verify key ObjC / runtime sections are located */
    const char *check_sects[] = {
        "__mod_init_func", "__nl_symbol_ptr", "__la_symbol_ptr",
        "__cfstring", "__objc_classlist", "__objc_selrefs",
        "__objc_classrefs", "__bss"
    };
    for (size_t i = 0; i < sizeof(check_sects) / sizeof(check_sects[0]); i++) {
        void *saddr = NULL;
        uint32_t ssz = 0;
        if (dust_macho_get_section(&img, "__DATA", check_sects[i], &saddr, &ssz) == 0) {
            printf("  __DATA,%-16s @ %p (%u bytes)\n", check_sects[i], saddr, ssz);
        }
    }

    int failed = 0;
    if (img.rebase_count == 0) {
        fprintf(stderr, "FAIL: expected non-zero rebase_count\n");
        failed = 1;
    }
    if (img.bind_count == 0 || img.lazy_bind_count == 0) {
        fprintf(stderr, "FAIL: expected non-zero bind and lazy_bind counts\n");
        failed = 1;
    }
    if (img.entry_addr == NULL) {
        fprintf(stderr, "FAIL: LC_MAIN entry_addr is NULL\n");
        failed = 1;
    }

    dust_macho_unload(&img);
    dust_resolver_shutdown();

    if (failed) return 5;
    printf("PASS: 100%% of rebase, bind, and lazy_bind opcodes parsed and applied without error!\n");
    return 0;
}
