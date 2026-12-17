// SPDX-License-Identifier: GPL-2.0-only
    .section .rodata.seedswap_sig_nso, "a"
    .balign 16
    .global seedswap_sig_nso
seedswap_sig_nso:
    .incbin "plugin/seedswap-sig.nso"
    .global seedswap_sig_nso_end
seedswap_sig_nso_end:
