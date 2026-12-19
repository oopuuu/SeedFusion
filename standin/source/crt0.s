// SPDX-License-Identifier: GPL-2.0-only
// The start of a module that rtld loads as a game's subsdk: the word at
// offset 4 locates MOD0, which tells rtld where the module's dynamic section,
// BSS and module object are. rtld relocates the module, binds its imports
// and runs its DT_INIT (standinInit); this entry is never called.

.section ".text.crt0", "ax"
.global __module_start
.hidden __module_start
// The first word is the form older modules have, a branch over the second
// (0x14000002). A game's rtld tells the module's kind by it: a newer SDK's
// (a native Switch 2 game's) takes any word other than this, 0 or 0xEA000000
// for the newer form, and then reads the third word as the offset of one
// more header; with "b ." here that word was whatever code came next, and
// the game closed as the module was loaded (2026-12-01).
__module_start:
    b 1f
    .word __nx_mod0 - __module_start
1:
    b .

.section ".rodata.mod0", "a"
.align 2
__nx_mod0:
    .ascii "MOD0"
    .word __dynamic_start__ - __nx_mod0
    .word __bss_start__ - __nx_mod0
    .word __bss_end__ - __nx_mod0
    .word __eh_frame_hdr_start__ - __nx_mod0
    .word __eh_frame_hdr_end__ - __nx_mod0
    .word kaihenModuleObject - __nx_mod0
