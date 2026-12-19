#pragma once

#include <stddef.h>
#include <stdint.h>

#include "chip.h"

// How a frame of a call stack was found.
enum {
    UNWIND_REGS,      // the core's own registers
    UNWIND_CFI,       // the ELF file's call frame information
    UNWIND_CODE,      // the function's own instructions: what its prologue pushed, or its epilogue has
                      // left to restore
    UNWIND_EXCEPTION, // the registers an exception saved on the stack when it interrupted the code
    UNWIND_SCAN,      // a return address found on the stack, which may be left from an earlier call
};

typedef struct {
    uint32_t pc, sp;
    // The exception the frame's code runs in, 0 in Thread mode.
    uint16_t exception;
    uint8_t how;
} unwind_frame_t;

// Reads, without changing anything, the calls that led to where the core stands, innermost first,
// up to main when the names say where it is, and returns how many frames, at most max.
int unwind_calls(chip_t *m, int core, unwind_frame_t *out, int max);
// The same from registers taken earlier with unwind_start, for the profiler, which only learns that
// an instruction is the one to record once it has run, and one instruction leaves the stack
// above where its stack pointer was as it found it.
typedef struct {
    uint32_t r[16], ipsr, control, psp;
} unwind_start_t;
void unwind_start(chip_t *m, int core, unwind_start_t *from);
int unwind_calls_from(chip_t *m, int core, const unwind_start_t *from, unwind_frame_t *out, int max);
const char *unwind_exception_name(unsigned exception, char *buf, size_t len);
