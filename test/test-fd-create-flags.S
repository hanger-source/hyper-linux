/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Regression coverage for Chromium's memfd/eventfd feature probes. */
.text
.global _start
_start:
    adr x0, name
    mov w1, #-1
    mov x8, #279
    svc #0
    cmn x0, #22
    b.ne fail

    adr x0, name
    mov w1, #0x20
    mov x8, #279
    svc #0
    cmn x0, #22
    b.ne fail

    adr x0, name
    mov w1, #0x18
    mov x8, #279
    svc #0
    cmn x0, #22
    b.ne fail

    adr x0, name
    mov w1, #1
    mov x8, #279
    svc #0
    tbnz x0, #63, fail
    mov x19, x0
    mov x1, #1
    mov x8, #25
    svc #0
    cmp x0, #1
    b.ne fail
    mov x0, x19
    mov x8, #57
    svc #0

    mov x0, #0
    mov w1, #-1
    mov x8, #19
    svc #0
    cmn x0, #22
    b.ne fail

    mov x0, #42
    mov x1, #0x800
    mov x8, #19
    svc #0
    tbnz x0, #63, fail
    mov x19, x0
    sub sp, sp, #16
    mov x1, sp
    mov x2, #8
    mov x8, #63
    svc #0
    cmp x0, #8
    b.ne fail
    ldr x0, [sp]
    cmp x0, #42
    b.ne fail
    add sp, sp, #16
    mov x0, x19
    mov x8, #57
    svc #0

    mov x0, #1
    adr x1, success
    mov x2, #(success_end - success)
    mov x8, #64
    svc #0
    mov x0, #0
    b exit
fail:
    mov x0, #1
exit:
    mov x8, #93
    svc #0
name:
    .asciz "fd-flags-test"
success:
    .ascii "fd-create-flags passed\n"
success_end:
