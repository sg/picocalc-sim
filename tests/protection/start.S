// The parts of the protection test that need exact instructions: the vector table, the handlers'
// entry code, and the code whose faults the test provokes, each at a label the test can compare
// with the return address a fault stacked.
    .syntax unified
    .cpu cortex-m33
    .fpu fpv5-sp-d16
    .thumb

#define MAIN_STACK_TOP 0x20080000

// ------------------------------------------------------------------ Vectors and image block
    .section .vectors, "ax"
vectors:
    .word MAIN_STACK_TOP
    .word reset + 1
    .word unexpected_entry + 1  // NMI
    .word fault_entry + 1       // HardFault
    .word fault_entry + 1       // MemManage
    .word fault_entry + 1       // BusFault
    .word fault_entry + 1       // UsageFault
    .word fault_entry + 1       // SecureFault
    .word 0, 0, 0
    .word svc_entry + 1
    .word 0, 0
    .word unexpected_entry + 1  // PendSV
    .word unexpected_entry + 1  // SysTick
    .rept 52
    .word unexpected_entry + 1
    .endr

    // The IMAGE_DEF that lets the boot ROM launch this from RAM.
    .p2align 2
    .word 0xffffded3
    .byte 0x42, 0x01
    .hword 0x1021               // EXE, Secure, Arm, RP2350
    .byte 0x03, 0x02
    .hword 0
    .word vectors
    .byte 0xff
    .hword 3
    .byte 0
    .word 0
    .word 0xab123579

    .text
    .thumb_func
reset:
    ldr r0, =MAIN_STACK_TOP
    msr msp, r0
    ldr r0, =__bss_start
    ldr r1, =__bss_end
    movs r2, #0
2:  cmp r0, r1
    bhs 3f
    str r2, [r0], #4
    b 2b
3:  bl main
1:  b 1b

    .thumb_func
unexpected_entry:
    mrs r0, ipsr
    bl unexpected
1:  b 1b

// Every fault comes here. The main stack's limit is lifted before anything is pushed, as crossing
// it may be the fault. on_fault returns the EXC_RETURN to leave with and, if not zero, the main
// stack pointer to leave on.
    .thumb_func
fault_entry:
    mrs r0, msplim
    ldr r1, =fault_msplim
    str r0, [r1]
    ldr r1, =fault_r4
    str r4, [r1]
    movs r0, #0
    msr msplim, r0
    mov r0, lr
    mov r1, sp
    push {r4, lr}
    bl on_fault
    pop {r4, lr}
    cbz r1, 1f
    mov sp, r1
1:  bx r0

    .thumb_func
svc_entry:
    tst lr, #4
    ite eq
    mrseq r0, msp
    mrsne r0, psp
    mov r1, lr
    push {r4, lr}
    bl on_svc
    pop {r4, lr}
    cbz r1, 1f
    mov sp, r1
1:  bx r0

// ------------------------------------------------------------------ Running code on the process stack

// Runs the function at r0 with r1 and r2 as its arguments in Thread mode on the process stack,
// unprivileged if r3 is 1, and returns what it returns or what the fault that ended it left.
    .global run
    .thumb_func
run:
    push {r3-r11, lr}
    svc #0
    pop {r3-r11, pc}

    .global run_exit
    .thumb_func
run_exit:
    svc #1
1:  b 1b

// Where code that was meant to fault ends up if it did not.
    .thumb_func
survived:
    ldr r1, =safe_sp
    ldr r1, [r1]
    mov sp, r1
    movw r0, #0x600d
    bx lr

// ------------------------------------------------------------------ Stack limit on the process stack

// Each of these takes the stack's limit in r0, puts sp a little above it, and runs one instruction
// that leaves sp below the limit, or for the last two exactly at it. VPUSH and VLDMDB have more
// room because the fault's frame then has the floating-point registers in it.
    .macro lower name, room, insn:vararg
    .global v_\name, site_\name
    .thumb_func
v_\name:
    add r1, r0, #\room
    mov sp, r1
    movs r2, #128
    mvn r3, #127
    sub r4, r0, #8
site_\name:
    \insn
    b survived
    .endm

    lower sub16, 64, sub sp, #128
    lower sub32, 64, sub.w sp, sp, #128
    lower subreg, 64, sub.w sp, sp, r2
    lower addneg, 64, add sp, r3
    lower movsp, 64, mov sp, r4
    lower push, 32, push {r0-r7, lr}
    lower stmdb, 32, stmdb sp!, {r3-r11}
    lower strpre, 32, str r2, [sp, #-36]!
    lower strdpre, 32, strd r2, r3, [sp, #-40]!
    lower vpush, 112, vpush {d0-d15}
    lower ldrpost, 64, ldr r5, [sp], #-128
    lower ldmdb, 32, ldmdb sp!, {r1-r9}
    lower ldrdpost, 64, ldrd r5, r6, [sp], #-128
    lower ldrbpost, 64, ldrb r5, [sp], #-128
    lower vldmdb, 112, vldmdb sp!, {d0-d15}
    lower pushfits, 16, push {r4-r7}
    lower movfits, 64, mov sp, r0

// Calls itself until the stack runs out, counting the calls in r4.
    .global v_recurse, site_recurse
    .thumb_func
v_recurse:
site_recurse:
    push {r4, lr}
    adds r0, #1
    mov r4, r0
    bl v_recurse
    pop {r4, pc}

// Takes an exception with sp 16 bytes above the limit in r0, too little for its frame.
    .global v_svc_low, site_svc_low
    .thumb_func
v_svc_low:
    add r1, r0, #16
    mov sp, r1
site_svc_low:
    svc #2
    b survived

// MSR puts sp below the limit in r0 without a fault; an instruction that then moves sp is held to
// the limit by where it leaves sp. The word at r1 counts the steps that did not fault.
    .global v_msr_under, site_msr_under
    .thumb_func
v_msr_under:
    sub r2, r0, #64
    msr psp, r2
    movs r3, #1
    str r3, [r1]
    add sp, #128
    movs r3, #2
    str r3, [r1]
    msr psp, r2
    movs r3, #3
    str r3, [r1]
site_msr_under:
    add sp, #8
    b survived

// The same with the limit raised above sp instead.
    .global v_limit_raised, site_limit_raised
    .thumb_func
v_limit_raised:
    add r2, r0, #256
    mov sp, r2
    add r3, r0, #512
    msr psplim, r3
    movs r3, #1
    str r3, [r1]
    add sp, #512
    movs r3, #2
    str r3, [r1]
    add r3, r0, #1024
    msr psplim, r3
    movs r3, #3
    str r3, [r1]
site_limit_raised:
    sub sp, #8
    b survived

// ------------------------------------------------------------------ Stack limit on the main stack

// These run as the test itself does, in Thread mode on the main stack, and set that stack's limit
// just below sp. The fault handler cannot return to a frame that was never pushed, so it comes
// back to the label given here, where sp is put back as it is now.
    .macro come_back_to label
    ldr r0, =recover_sp
    mov r1, sp
    str r1, [r0]
    ldr r0, =recover_pc
    adr.w r1, \label
    str r1, [r0]
    .endm

    .macro back_here
    ldr r0, =recover_sp
    ldr r0, [r0]
    mov sp, r0
    movs r0, #0
    msr msplim, r0
    pop {r3-r11, pc}
    .endm

    .global msp_push_low, site_msp_push
    .thumb_func
msp_push_low:
    push {r3-r11, lr}
    come_back_to 9f
    mov r1, sp
    subs r1, #16
    msr msplim, r1
    push {r4-r7}
site_msp_push:
    push {r4}
9:  back_here

    .global msp_svc_low, site_msp_svc
    .thumb_func
msp_svc_low:
    push {r3-r11, lr}
    come_back_to 9f
    mov r1, sp
    subs r1, #16
    msr msplim, r1
site_msp_svc:
    svc #2
9:  back_here

// BLXNS to the Non-secure function at r0 with no room for the two words it pushes.
    .global msp_blxns_low, site_msp_blxns
    .thumb_func
msp_blxns_low:
    push {r3-r11, lr}
    bic r12, r0, #1
    come_back_to 9f
    mov r1, sp
    msr msplim, r1
site_msp_blxns:
    blxns r12
9:  back_here

// With CCR.STKOFHFNMIGN set and FAULTMASK raising the priority above HardFault's, the limit is not
// applied: returns 0x600d.
    .global msp_limit_ignored
    .thumb_func
msp_limit_ignored:
    push {r3-r11, lr}
    ldr r4, =0xe000ed14
    ldr r5, [r4]
    orr r1, r5, #0x400
    str r1, [r4]
    cpsid f
    mov r1, sp
    subs r1, #16
    msr msplim, r1
    push {r0-r7}
    pop {r0-r7}
    movs r1, #0
    msr msplim, r1
    cpsie f
    str r5, [r4]
    movw r0, #0x600d
    pop {r3-r11, pc}

// ------------------------------------------------------------------ Unprivileged code

// Stores at r0 what MRS reads of each special register, then tries to change those that
// unprivileged code may not, and stores CONTROL and the flags as they are after that.
    .global v_special_registers
    .thumb_func
v_special_registers:
    mrs r1, msp
    str r1, [r0, #0]
    mrs r1, psp
    str r1, [r0, #4]
    mrs r1, psplim
    str r1, [r0, #8]
    mrs r1, basepri
    str r1, [r0, #12]
    mrs r1, control
    str r1, [r0, #16]
    mrs r1, primask
    str r1, [r0, #20]
    mrs r1, faultmask
    str r1, [r0, #24]
    ldr r2, [r0, #40]
    cbz r2, 1f
    movs r1, #0
    msr basepri, r1
    msr psplim, r1
    msr control, r1
    movs r1, #1
    msr primask, r1
    msr faultmask, r1
    cpsid i
    cpsid f
1:  mrs r1, control
    str r1, [r0, #28]
    mov r1, #0xf0000000
    msr apsr_nzcvq, r1
    mrs r1, apsr
    str r1, [r0, #32]
    movs r0, #0
    bx lr

// Leaf functions, so a fault handler can resume a refused access at its return address.
    .global leaf_load, site_load
    .thumb_func
leaf_load:
site_load:
    ldr r0, [r0]
    bx lr

    .global leaf_store, site_store
    .thumb_func
leaf_store:
site_store:
    str r1, [r0]
    bx lr

    .global leaf_ldrt, site_ldrt
    .thumb_func
leaf_ldrt:
site_ldrt:
    ldrt r0, [r0]
    bx lr

    .global leaf_strt, site_strt
    .thumb_func
leaf_strt:
site_strt:
    strt r1, [r0]
    bx lr

    .global leaf_sp_ns, site_sp_ns
    .thumb_func
leaf_sp_ns:
site_sp_ns:
    msr sp_ns, r0
    bx lr

    .global leaf_get_sp_ns
    .thumb_func
leaf_get_sp_ns:
    mrs r0, sp_ns
    bx lr

    .global leaf_fp, site_fp
    .thumb_func
leaf_fp:
site_fp:
    vmov s0, r0
    vmov r0, s0
    bx lr

// ------------------------------------------------------------------ Exception frames

// Takes an exception with sp at r0.
    .global v_svc_at, site_svc_at
    .thumb_func
v_svc_at:
    mov sp, r0
site_svc_at:
    svc #2
    b survived

// Returns from an exception with the process stack pointer at r0.
    .global v_return_at
    .thumb_func
v_return_at:
    svc #3
    b survived

// ------------------------------------------------------------------ Non-secure state

    .text
    .global call_ns
    .thumb_func
call_ns:
    push {r3-r11, lr}
    bic r12, r0, #1
    mov r0, r1
    blxns r12
    pop {r3-r11, pc}

// A load-exclusive from r0, unless that is zero, and then a store-exclusive of r2 to r1, whose
// result is returned.
    .macro pair name, load, store
    .global \name
    .thumb_func
\name:
    clrex
    cbz r0, 1f
    \load r3, [r0]
1:  \store r0, r2, [r1]
    bx lr
    .endm

    pair excl_pair, ldrex, strex
    pair excl_pair_b, ldrexb, strexb
    pair excl_pair_h, ldrexh, strexh

    .section .ns_text, "ax"
    .global ns_lower_sp
    .thumb_func
ns_lower_sp:
    mov r1, sp
    sub sp, #128
    mov sp, r1
    bx lr

    .global ns_load
    .thumb_func
ns_load:
    ldr r0, [r0]
    bx lr
