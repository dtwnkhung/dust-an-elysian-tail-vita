/*
 * abi_bridge.S — ARMv7 softfp Objective-C msgSend & Mach-O LC_MAIN bridge
 *
 * iOS ARMv7 uses softfp (AAPCS: float/double args in r0-r3 & stack).
 * These trampolines save {r0-r3, r4, lr} (24 bytes, 8-byte aligned), call
 * the C IMP lookup, restore all argument registers and lr untouched, and
 * tail-branch via `bx r12` (supporting both ARM and Thumb IMPs).
 */
    .syntax unified
    .arch armv7-a
    .arm

    .extern dust_objc_lookup_imp
    .extern dust_objc_lookup_super_imp
    .extern dust_objc_lookup_super2_imp

/* --------------------------------------------------------------------------
 * Universal ARMv7 4-byte -> 8-byte SP alignment trampoline
 *
 * iOS ARMv7 ABI only guarantees 4-byte stack alignment (SP % 4 == 0), while
 * VitaSDK AAPCS / vitaGL / newlib NEON code emits `vld1.64 [sp :64]` which
 * faults with SCE_DBG_DATA_ABORT_EXCEPTION on real PS Vita Cortex-A9 when
 * SP % 8 == 4.
 *
 * Entry: r12 = target function (ARM or Thumb, bit 0 preserved), r0-r3 & stack
 *        hold caller arguments.
 * Fast path: if SP % 8 == 0, tail-branches directly via `bxeq r12`.
 * Slow path: aligns SP to 8 bytes, copies 12 stack arg words (48 bytes),
 *            calls `blx r5`, restores SP and returns untouched r0/r1.
 * -------------------------------------------------------------------------- */
    .global dust_sp_align_trampoline
    .type   dust_sp_align_trampoline, %function
    .align  2
dust_sp_align_trampoline:
    tst     sp, #4
    bxeq    r12
    push    {r4, r5, lr}        /* SP was 4 mod 8 -> SP-12 is 0 mod 8 */
    mov     r4, sp              /* r4 = aligned SP; caller SP_in = r4 + 12 */
    mov     r5, r12             /* r5 = target function (Thumb bit intact) */
    sub     sp, sp, #48         /* 48 bytes (12 arg words), SP stays 0 mod 8 */
    add     r12, r4, #12
    ldr     lr, [r12, #0]
    str     lr, [sp, #0]
    ldr     lr, [r12, #4]
    str     lr, [sp, #4]
    ldr     lr, [r12, #8]
    str     lr, [sp, #8]
    ldr     lr, [r12, #12]
    str     lr, [sp, #12]
    ldr     lr, [r12, #16]
    str     lr, [sp, #16]
    ldr     lr, [r12, #20]
    str     lr, [sp, #20]
    ldr     lr, [r12, #24]
    str     lr, [sp, #24]
    ldr     lr, [r12, #28]
    str     lr, [sp, #28]
    ldr     lr, [r12, #32]
    str     lr, [sp, #32]
    ldr     lr, [r12, #36]
    str     lr, [sp, #36]
    ldr     lr, [r12, #40]
    str     lr, [sp, #40]
    ldr     lr, [r12, #44]
    str     lr, [sp, #44]
    blx     r5
    mov     sp, r4
    pop     {r4, r5, pc}
    .size   dust_sp_align_trampoline, .-dust_sp_align_trampoline

/* --------------------------------------------------------------------------
 * id objc_msgSend(id self, SEL _cmd, ...)
 * -------------------------------------------------------------------------- */
    .global dust_objc_msgSend
    .type   dust_objc_msgSend, %function
    .align  2
dust_objc_msgSend:
    cmp     r0, #0
    beq     .L_msgSend_nil
    push    {r0, r1, r2, r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    bl      dust_objc_lookup_imp
    mov     sp, r4
    mov     r12, r0
    pop     {r0, r1, r2, r3, r4, lr}
    cmp     r12, #0
    beq     .L_msgSend_nil
    b       dust_sp_align_trampoline
.L_msgSend_nil:
    mov     r0, #0
    mov     r1, #0
    bx      lr
    .size   dust_objc_msgSend, .-dust_objc_msgSend

/* --------------------------------------------------------------------------
 * id objc_msgSendSuper(struct objc_super *super, SEL _cmd, ...)
 *   struct objc_super { id receiver; Class super_class; };
 * Replaces r0 with super->receiver before tail-branching to the IMP.
 * -------------------------------------------------------------------------- */
    .global dust_objc_msgSendSuper
    .type   dust_objc_msgSendSuper, %function
    .align  2
dust_objc_msgSendSuper:
    cmp     r0, #0
    beq     .L_msgSend_nil
    push    {r0, r1, r2, r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    bl      dust_objc_lookup_super_imp
    mov     sp, r4
    mov     r12, r0
    pop     {r0, r1, r2, r3, r4, lr}
    cmp     r12, #0
    beq     .L_msgSend_nil
    ldr     r0, [r0]            /* r0 = super->receiver */
    cmp     r0, #0
    beq     .L_msgSend_nil
    b       dust_sp_align_trampoline
    .size   dust_objc_msgSendSuper, .-dust_objc_msgSendSuper

/* --------------------------------------------------------------------------
 * id objc_msgSendSuper2(struct objc_super *super, SEL _cmd, ...)
 *   struct objc_super { id receiver; Class current_class; };
 * -------------------------------------------------------------------------- */
    .global dust_objc_msgSendSuper2
    .type   dust_objc_msgSendSuper2, %function
    .align  2
dust_objc_msgSendSuper2:
    cmp     r0, #0
    beq     .L_msgSend_nil
    push    {r0, r1, r2, r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    bl      dust_objc_lookup_super2_imp
    mov     sp, r4
    mov     r12, r0
    pop     {r0, r1, r2, r3, r4, lr}
    cmp     r12, #0
    beq     .L_msgSend_nil
    ldr     r0, [r0]            /* r0 = super->receiver */
    cmp     r0, #0
    beq     .L_msgSend_nil
    b       dust_sp_align_trampoline
    .size   dust_objc_msgSendSuper2, .-dust_objc_msgSendSuper2

/* --------------------------------------------------------------------------
 * void objc_msgSend_stret(void *stret_out, id self, SEL _cmd, ...)
 * -------------------------------------------------------------------------- */
    .global dust_objc_msgSend_stret
    .type   dust_objc_msgSend_stret, %function
    .align  2
dust_objc_msgSend_stret:
    cmp     r1, #0
    bxeq    lr
    push    {r0, r1, r2, r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    mov     r0, r1              /* self */
    mov     r1, r2              /* _cmd */
    bl      dust_objc_lookup_imp
    mov     sp, r4
    mov     r12, r0
    pop     {r0, r1, r2, r3, r4, lr}
    cmp     r12, #0
    bxeq    lr
    b       dust_sp_align_trampoline
    .size   dust_objc_msgSend_stret, .-dust_objc_msgSend_stret

/* --------------------------------------------------------------------------
 * void objc_msgSendSuper_stret(void *stret_out, struct objc_super *super, SEL _cmd, ...)
 * -------------------------------------------------------------------------- */
    .global dust_objc_msgSendSuper_stret
    .type   dust_objc_msgSendSuper_stret, %function
    .align  2
dust_objc_msgSendSuper_stret:
    cmp     r1, #0
    bxeq    lr
    push    {r0, r1, r2, r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    mov     r0, r1              /* super */
    mov     r1, r2              /* _cmd */
    bl      dust_objc_lookup_super_imp
    mov     sp, r4
    mov     r12, r0
    pop     {r0, r1, r2, r3, r4, lr}
    cmp     r12, #0
    bxeq    lr
    ldr     r1, [r1]            /* r1 = super->receiver */
    cmp     r1, #0
    bxeq    lr
    b       dust_sp_align_trampoline
    .size   dust_objc_msgSendSuper_stret, .-dust_objc_msgSendSuper_stret

/* --------------------------------------------------------------------------
 * void objc_msgSendSuper2_stret(void *stret_out, struct objc_super *super, SEL _cmd, ...)
 * -------------------------------------------------------------------------- */
    .global dust_objc_msgSendSuper2_stret
    .type   dust_objc_msgSendSuper2_stret, %function
    .align  2
dust_objc_msgSendSuper2_stret:
    cmp     r1, #0
    bxeq    lr
    push    {r0, r1, r2, r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    mov     r0, r1              /* super */
    mov     r1, r2              /* _cmd */
    bl      dust_objc_lookup_super2_imp
    mov     sp, r4
    mov     r12, r0
    pop     {r0, r1, r2, r3, r4, lr}
    cmp     r12, #0
    bxeq    lr
    ldr     r1, [r1]            /* r1 = super->receiver */
    cmp     r1, #0
    bxeq    lr
    b       dust_sp_align_trampoline
    .size   dust_objc_msgSendSuper2_stret, .-dust_objc_msgSendSuper2_stret

/* --------------------------------------------------------------------------
 * int dust_call_macho_main(void *entry, int argc, char **argv,
 *                          char **envp, char **apple)
 * Preserves AAPCS callee-saved r9 across Darwin ARMv7 call (where r9 is scratch)
 * while maintaining 8-byte stack alignment (4 regs = 16 bytes pushed).
 * -------------------------------------------------------------------------- */
    .global dust_call_macho_main
    .type   dust_call_macho_main, %function
    .align  2
dust_call_macho_main:
    push    {r4, r5, r9, lr}
    mov     r12, r0             /* entry (may have Thumb bit 0 set) */
    mov     r0, r1              /* argc */
    mov     r1, r2              /* argv */
    mov     r2, r3              /* envp */
    ldr     r3, [sp, #16]       /* apple (5th arg above 16-byte push) */
    blx     r12
    pop     {r4, r5, r9, pc}
    .size   dust_call_macho_main, .-dust_call_macho_main

/* --------------------------------------------------------------------------
 * void dust_call_darwin_void(void (*fn)(void))
 * Preserves AAPCS r9 across Darwin ARMv7 __mod_init_func / void callbacks.
 * -------------------------------------------------------------------------- */
    .global dust_call_darwin_void
    .type   dust_call_darwin_void, %function
    .align  2
dust_call_darwin_void:
    push    {r4, r5, r9, lr}
    blx     r0
    pop     {r4, r5, r9, pc}
    .size   dust_call_darwin_void, .-dust_call_darwin_void

/* --------------------------------------------------------------------------
 * void *dust_call_darwin_ptr(void *(*fn)(void *), void *arg)
 * Preserves AAPCS r9 across Darwin ARMv7 pthread start routines.
 * -------------------------------------------------------------------------- */
    .global dust_call_darwin_ptr
    .type   dust_call_darwin_ptr, %function
    .align  2
dust_call_darwin_ptr:
    push    {r4, r5, r9, lr}
    mov     r12, r0
    mov     r0, r1
    blx     r12
    pop     {r4, r5, r9, pc}
    .size   dust_call_darwin_ptr, .-dust_call_darwin_ptr
