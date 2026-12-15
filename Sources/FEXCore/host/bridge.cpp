// FEX's scalar/vector fallback ABI. The caller supplies a host-selected
// function, up to three integer arguments and the address of Q0, Q1.
asm(R"(
.text
.p2align 2
.globl _fex_fallback
_fex_fallback:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    str x4, [sp, #16]
    mov x9, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    ldp q0, q1, [x4]
    blr x9
    ldr x4, [sp, #16]
    stp q0, q1, [x4]
    ldp x29, x30, [sp], #32
    ret
)");
