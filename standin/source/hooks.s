// SPDX-License-Identifier: GPL-2.0-only
// (nx2 fork) The stand-in module's entries. A patched system call in the
// game's SDK branches to its trampoline (standin.c writes them), which saves
// x29 and x30 and calls the entry for that call. The entry keeps every
// register a system call keeps, hands x0-x7 to standinSvc and returns its
// x0-x7, as the kernel would.

.section ".text.standin", "ax"

.macro ENTRY name, number
.global \name
.hidden \name
.type \name, %function
\name:
    sub sp, sp, #0x2c0
    str x16, [sp, #0x230]
    str x17, [sp, #0x238]
    mov x16, #\number
    b standinCommon
.endm

    ENTRY standinEntry16, 0x16
    ENTRY standinEntry12, 0x12
    ENTRY standinEntry17, 0x17
    ENTRY standinEntry18, 0x18
    ENTRY standinEntry21, 0x21
    ENTRY standinEntry22, 0x22

// The entry made the frame, kept x16 and x17 in it (an SDK's inline system
// call may keep values in them across the call) and put the call's number in
// x16.
.type standinCommon, %function
standinCommon:
    stp x0, x1, [sp, #0x00]
    stp x2, x3, [sp, #0x10]
    stp x4, x5, [sp, #0x20]
    stp x6, x7, [sp, #0x30]
    stp x8, x9, [sp, #0x40]
    stp x10, x11, [sp, #0x50]
    stp x12, x13, [sp, #0x60]
    stp x14, x15, [sp, #0x70]
    str x18, [sp, #0x80]
    stp x19, x30, [sp, #0x90]
    stp q0, q1, [sp, #0xa0]
    stp q2, q3, [sp, #0xc0]
    stp q4, q5, [sp, #0xe0]
    stp q6, q7, [sp, #0x100]
    stp q16, q17, [sp, #0x120]
    stp q18, q19, [sp, #0x140]
    stp q20, q21, [sp, #0x160]
    stp q22, q23, [sp, #0x180]
    stp q24, q25, [sp, #0x1a0]
    stp q26, q27, [sp, #0x1c0]
    stp q28, q29, [sp, #0x1e0]
    stp q30, q31, [sp, #0x200]
    mrs x9, fpcr
    mrs x10, fpsr
    str x9, [sp, #0x220]
    str x10, [sp, #0x228]
    mov x0, sp
    mov w1, w16
    bl standinSvc
    ldr x9, [sp, #0x220]
    ldr x10, [sp, #0x228]
    msr fpcr, x9
    msr fpsr, x10
    ldp q0, q1, [sp, #0xa0]
    ldp q2, q3, [sp, #0xc0]
    ldp q4, q5, [sp, #0xe0]
    ldp q6, q7, [sp, #0x100]
    ldp q16, q17, [sp, #0x120]
    ldp q18, q19, [sp, #0x140]
    ldp q20, q21, [sp, #0x160]
    ldp q22, q23, [sp, #0x180]
    ldp q24, q25, [sp, #0x1a0]
    ldp q26, q27, [sp, #0x1c0]
    ldp q28, q29, [sp, #0x1e0]
    ldp q30, q31, [sp, #0x200]
    ldp x0, x1, [sp, #0x00]
    ldp x2, x3, [sp, #0x10]
    ldp x4, x5, [sp, #0x20]
    ldp x6, x7, [sp, #0x30]
    ldp x8, x9, [sp, #0x40]
    ldp x10, x11, [sp, #0x50]
    ldp x12, x13, [sp, #0x60]
    ldp x14, x15, [sp, #0x70]
    ldr x18, [sp, #0x80]
    ldr x16, [sp, #0x230]
    ldr x17, [sp, #0x238]
    ldp x19, x30, [sp, #0x90]
    add sp, sp, #0x2c0
    ret

// The trampolines, written at start: four instructions each, brk until then.
.section ".text.standin_tramp", "ax"
.balign 16
.global standinTrampolines
.hidden standinTrampolines
standinTrampolines:
    .fill 64 * 4, 4, 0xd4200000
