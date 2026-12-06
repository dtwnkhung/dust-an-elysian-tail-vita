#ifndef DUST_ABI_BRIDGE_H
#define DUST_ABI_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Implemented by src/objc/objc_runtime.c (@objc-runtime):
 * Given (self, sel) or (objc_super *, sel), returns the C/ObjC IMP function
 * pointer to tail-call, or NULL if unimplemented.
 */
void *dust_objc_lookup_imp(void *self, const char *sel);
void *dust_objc_lookup_super_imp(void *super_struct, const char *sel);
void *dust_objc_lookup_super2_imp(void *super_struct, const char *sel);

/*
 * ARMv7 assembly trampolines (src/loader/abi_bridge.S) that preserve all
 * softfp registers (r0-r3) and stack arguments across the C lookup and
 * tail-branch via `bx r12`.
 */
void dust_objc_msgSend(void);
void dust_objc_msgSendSuper(void);
void dust_objc_msgSendSuper2(void);
void dust_objc_msgSend_stret(void);
void dust_objc_msgSendSuper_stret(void);
void dust_objc_msgSendSuper2_stret(void);

/*
 * Invoke the Mach-O LC_MAIN entry point (preserving AAPCS callee-saved r9
 * across the Darwin ARMv7 call, where r9 is caller-saved/volatile):
 *   int main(int argc, char **argv, char **envp, char **apple)
 */
int dust_call_macho_main(void *entry, int argc, char **argv, char **envp, char **apple);

/*
 * Invoke Darwin ARMv7 function pointers while preserving AAPCS callee-saved r9.
 */
void  dust_call_darwin_void(void (*fn)(void));
void *dust_call_darwin_ptr(void *(*fn)(void *), void *arg);

#ifdef __cplusplus
}
#endif

#endif /* DUST_ABI_BRIDGE_H */
