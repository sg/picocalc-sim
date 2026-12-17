#pragma once

#include <stdbool.h>
#include <stdint.h>

// Thumb instruction disassembler for the debugger window: ARMv6-M for the RP2040's Cortex-M0+, and
// ARMv8-M Mainline with the DSP and floating-point extensions for the RP2350's Cortex-M33. The text
// follows GNU objdump's syntax, so it reads the same as GDB's disassembly of the same code.

enum {
    DISASM_V6M = 1,
};

typedef enum {
    DISASM_PLAIN,
    DISASM_BRANCH,
    DISASM_CALL,
    // A pc-relative load or address: the target is where the value is read from.
    DISASM_LITERAL,
} disasm_kind_t;

typedef struct {
    unsigned len;
    bool undefined;
    disasm_kind_t kind;
    uint32_t target;
    // Mnemonic, a tab, then the operands.
    char text[96];
    // objdump's note after the "@", such as an immediate in hex or a literal's address; empty if none.
    char comment[64];
} disasm_insn_t;

// Decodes the instruction at addr from its first two halfwords (hw2 is ignored for a 16-bit one) and
// returns its length in bytes. itstate carries an IT block's condition from one instruction to the
// next; start it at 0 outside a block.
unsigned disasm_thumb(uint32_t addr, uint16_t hw1, uint16_t hw2, unsigned flags, uint8_t *itstate,
                      disasm_insn_t *out);
// Whether hw1 starts a 32-bit instruction.
bool disasm_is_32bit(uint16_t hw1);
