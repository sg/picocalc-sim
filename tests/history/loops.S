// Loops whose instructions and turns ci/history-test.sh knows exactly.
.syntax unified
.cpu cortex-m0plus
#ifdef __ARM_ARCH_8M_MAIN__
.cpu cortex-m33
#endif
.thumb

.macro FUNC name
.section .text.\name, "ax"
.global \name
.type \name, %function
.thumb_func
\name:
.endm

// uint32_t loop_plain(uint32_t turns): three instructions a turn.
FUNC loop_plain
    movs r1, #0
1:  adds r1, r1, r0
    subs r0, #1
    bne 1b
    mov r0, r1
    bx lr
.size loop_plain, . - loop_plain

// uint32_t loop_nested(uint32_t outer, uint32_t inner): a two-instruction loop in each turn of
// another.
FUNC loop_nested
    movs r3, #0
1:  mov r2, r1
2:  adds r3, #1
    subs r2, #1
    bne 2b
    subs r0, #1
    bne 1b
    mov r0, r3
    bx lr
.size loop_nested, . - loop_nested

FUNC leaf
    adds r0, #3
    bx lr
.size leaf, . - leaf

// uint32_t loop_calls(uint32_t turns): each turn calls leaf, so it is made of several runs.
FUNC loop_calls
    push {r4, r5, r6, lr}
    mov r4, r0
    movs r5, #0
1:  mov r0, r5
    bl leaf
    mov r5, r0
    subs r4, #1
    bne 1b
    mov r0, r5
    pop {r4, r5, r6, pc}
.size loop_calls, . - loop_calls

.macro PART name
.type \name, %function
.thumb_func
\name:
.endm

// uint32_t loop_twins(void): six turns of twin_j, twin_t, six turns of twin_i, twin_t and twin_i
// once more, each part ending in a jump through a table so that every turn is the same run of
// instructions; "a count of 6, twin_t, twin_i" then comes twice, with the counts of different
// loops.
FUNC loop_twins
    push {r4, lr}
    movs r4, #0
    adr r3, twin_table
    b twin_j
// The parts are apart in memory in the order they run in, so that none runs on into the next.
PART twin_end
    mov r0, r4
    pop {r4, pc}
.size twin_end, . - twin_end
PART twin_j
    ldmia r3!, {r2}
    bx r2
.size twin_j, . - twin_j
    nop
PART twin_i
    ldmia r3!, {r2}
    bx r2
.size twin_i, . - twin_i
    nop
PART twin_t
    adds r4, #1
    ldmia r3!, {r2}
    bx r2
.size twin_t, . - twin_t
.align 2
twin_table:
    .word twin_j, twin_j, twin_j, twin_j, twin_j, twin_t
    .word twin_i, twin_i, twin_i, twin_i, twin_i, twin_i, twin_t
    .word twin_i, twin_end
.size loop_twins, . - loop_twins

FUNC svc_once
    svc 0
    bx lr
.size svc_once, . - svc_once

FUNC fault_here
    udf 1
    bx lr
.size fault_here, . - fault_here
