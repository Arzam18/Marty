#if defined(__APPLE__)
    .section __DATA,__const
    .globl _MARTY_NNUE_DATA
    .globl _MARTY_NNUE_END
    .p2align 5
_MARTY_NNUE_DATA:
    .incbin "marty.nnue"
_MARTY_NNUE_END:
#elif defined(_WIN32) && defined(__i386__)
    .section .rdata,"dr"
    .globl _MARTY_NNUE_DATA
    .globl _MARTY_NNUE_END
    .p2align 5
_MARTY_NNUE_DATA:
    .incbin "marty.nnue"
_MARTY_NNUE_END:
#elif defined(_WIN32)
    .section .rdata,"dr"
    .globl MARTY_NNUE_DATA
    .globl MARTY_NNUE_END
    .p2align 5
MARTY_NNUE_DATA:
    .incbin "marty.nnue"
MARTY_NNUE_END:
#else
    .section .rodata
    .globl MARTY_NNUE_DATA
    .globl MARTY_NNUE_END
    .p2align 5
MARTY_NNUE_DATA:
    .incbin "marty.nnue"
MARTY_NNUE_END:
    .section .note.GNU-stack,"",@progbits
#endif
