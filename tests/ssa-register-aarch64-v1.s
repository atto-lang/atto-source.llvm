// Assembly-only reference, no execution claim.
.text
.globl atto_scalar_register_reference
atto_scalar_register_reference:
    ldrb w2, [x0]
    strb w2, [x1]
    mov x3, x2
    mov w4, w3
    ldr d0, [x0]
    str d0, [x1]
    fmov d1, d0
    ret
