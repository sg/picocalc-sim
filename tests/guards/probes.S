// Each probe runs one instruction that lowers sp, from the sp given in r0 with interrupts off, then
// puts sp back: void probe_NAME(uint32_t sp, uint32_t by).
.syntax unified
.cpu cortex-m0plus
#ifdef __ARM_ARCH_8M_MAIN__
.cpu cortex-m33
.fpu fpv5-sp-d16
#endif
.thumb

.macro PROBE name
.section .text.\name, "ax"
.global \name
.type \name, %function
.thumb_func
\name:
    mrs r3, primask
    cpsid i
    mov r12, sp
    mov sp, r0
.endm

.macro DONE name
    mov sp, r12
    msr primask, r3
    bx lr
.size \name, . - \name
.endm

PROBE probe_push
    push {r4, r5}
DONE probe_push

PROBE probe_push_one
    push {r4}
DONE probe_push_one

PROBE probe_sub
    sub sp, #16
DONE probe_sub

PROBE probe_mov
    mov sp, r1
DONE probe_mov

// Two overflows with sp put at the address in r1 between them.
PROBE probe_edge
    sub sp, #16
    mov sp, r1
    sub sp, #16
DONE probe_edge

PROBE probe_far
    push {r4, r5}
DONE probe_far

// A push by a thread on the process stack, which starts at the address given in r0.
.section .text.probe_psp, "ax"
.global probe_psp
.type probe_psp, %function
.thumb_func
probe_psp:
    mrs r3, primask
    cpsid i
    msr psp, r0
    mrs r1, control
    movs r2, #2
    orrs r2, r1
    msr control, r2
    isb
    push {r4, r5}
    msr control, r1
    isb
    msr primask, r3
    bx lr
.size probe_psp, . - probe_psp

PROBE probe_add_reg
    add sp, r1
DONE probe_add_reg

#ifdef __ARM_ARCH_8M_MAIN__
PROBE probe_push_wide
    stmdb sp!, {r4, r8}
DONE probe_push_wide

PROBE probe_str_back
    str lr, [sp, #-4]!
DONE probe_str_back

PROBE probe_strd_back
    strd r4, r5, [sp, #-8]!
DONE probe_strd_back

PROBE probe_sub_wide
    sub.w sp, sp, #24
DONE probe_sub_wide

PROBE probe_subw
    subw sp, sp, #20
DONE probe_subw

PROBE probe_sub_reg
    sub.w sp, sp, r1
DONE probe_sub_reg

PROBE probe_vpush
    vpush {d8}
DONE probe_vpush
#endif

// void edge_irq(uint32_t sp, volatile uint32_t *ispr, uint32_t bit): pends an interrupt with sp at
// the value given, so that the frame the core saves on taking it goes below that.
.section .text.edge_irq, "ax"
.global edge_irq
.type edge_irq, %function
.thumb_func
edge_irq:
    mov r12, sp
    mov sp, r0
    str r2, [r1]
    nop
    nop
    nop
    nop
    mov sp, r12
    bx lr
.size edge_irq, . - edge_irq
