// Loops that take a known time, run from RAM so that fetching them from flash adds nothing to it.
.syntax unified
.thumb

// uint32_t NAME(uint32_t n): n turns of a two-instruction loop.
.macro SPIN name
.section .time_critical.\name, "ax"
.global \name
.type \name, %function
.thumb_func
\name:
1:  subs r0, #1
    bne 1b
    bx lr
.size \name, . - \name
.endm

SPIN spin_light
SPIN spin_heavy
SPIN spin_deep
SPIN spin_tick
SPIN spin_core1

// uint32_t timed(uint32_t n, const uint32_t *word): n turns of a loop whose load takes two clock
// cycles where each add after it takes one.
.section .time_critical.timed, "ax"
.global timed
.type timed, %function
.thumb_func
timed:
    movs r3, #0
1:  ldr r2, [r1]
    adds r3, r3, r2
    adds r3, r3, #1
    subs r0, #1
    bne 1b
    mov r0, r3
    bx lr
.size timed, . - timed

// uint32_t hops(uint32_t n): n calls of hop(), which only returns, so that most of the time goes
// to instructions that call and return.
.section .time_critical.hops, "ax"
.global hops
.type hops, %function
.thumb_func
hops:
    push {r4, lr}
    movs r4, r0
1:  bl hop
    subs r4, #1
    bne 1b
    pop {r4, pc}
.size hops, . - hops
.global hop
.type hop, %function
.thumb_func
hop:
    bx lr
.size hop, . - hop

// void no_return(void): ends with its call of spin_forever(), so that the address the call would
// return to is the start of the function after it.
.section .time_critical.no_return, "ax"
.global no_return
.type no_return, %function
.thumb_func
no_return:
    push {r4, lr}
    bl spin_forever
.size no_return, . - no_return
.global after_no_return
.type after_no_return, %function
.thumb_func
after_no_return:
    bx lr
.size after_no_return, . - after_no_return
.global spin_forever
.type spin_forever, %function
.thumb_func
spin_forever:
1:  adds r0, #1
    b 1b
.size spin_forever, . - spin_forever
