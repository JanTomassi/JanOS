.section .boot,"ax"
.global _start
_start:
    msr daifset, #0xf
    mrs x1, CurrentEL
    cmp x1, #8
    b.ne 1f
    // EL2 -> EL1h, AArch64, interrupts masked.
    mov x2, #(1 << 31)
    msr hcr_el2, x2
    mov x2, #3
    msr cnthctl_el2, x2
    msr cntvoff_el2, xzr
    adr x2, 1f
    msr elr_el2, x2
    mov x2, #0x3c5
    msr spsr_el2, x2
    eret
1:
    msr spsel, #1
    ldr x2, =__stack_top
    mov sp, x2
    ldr x2, =__bss
    ldr x3, =__bss_end
2:
    cmp x2, x3
    b.hs 3f
    stp xzr, xzr, [x2], #16
    b 2b
3:
    ldr x2, =vectors
    msr vbar_el1, x2
    isb
    mov x0, x1
    bl kernel_main
4:
    wfe
    b 4b
