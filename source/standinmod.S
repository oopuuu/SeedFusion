// SPDX-License-Identifier: GPL-2.0-only
    .section .rodata.seedswap_standin_nso, "a"
    .balign 16
    .global seedswap_standin_nso
seedswap_standin_nso:
    .incbin "standin/standin.nso"
    .global seedswap_standin_nso_end
seedswap_standin_nso_end:

/* The same module with the language slot compiled in (make lang in standin/).
 * Only written into a game whose language was picked in the library. */
    .balign 16
    .global seedswap_standin_lang_nso
seedswap_standin_lang_nso:
    .incbin "standin/standin-lang.nso"
    .global seedswap_standin_lang_nso_end
seedswap_standin_lang_nso_end:
