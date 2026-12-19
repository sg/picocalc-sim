#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "uf2.h"

// ELF files from a firmware build. Their loadable segments are an image to write as picotool writes
// an ELF, and their function symbols let the emulator's messages say which function an address is
// in.

bool elf_file(const char *path);
// The segments' bytes at their load addresses, in 256-byte pages padded with zeros as picotool pads
// them when it makes a UF2 of the file. The family is the one the RP2350 image definition block
// gives, or the RP2040's for an image without one.
bool elf_load(const char *path, uf2_file_t *out, char *err, size_t errlen);

// The function and data symbols, the latter for a debugger to find variables by, and the call frame
// information in .debug_frame, by which a debugger finds the calls that led to an instruction.
typedef struct elf_symbols {
    struct elf_symbol *syms;
    size_t count, functions;
    char *names;
    uint8_t *frame;
    size_t frame_len;
    struct elf_fde *fdes;
    size_t nfdes;
    // Where main is, with a size of 0 when there is none, kept for the call stack to end at.
    uint32_t main_at, main_size;
    // The lowest address of each core's stack as the SDK's linker script gives it, or 0 where it
    // gives none or a stack of no size, as it does for core 1 in firmware that never starts it.
    uint32_t stack_bottom[2];
} elf_symbols_t;

// Returns false, with none kept, for a file that is not an ELF or has no function symbols.
bool elf_symbols_load(const char *path, elf_symbols_t *out);
void elf_symbols_free(elf_symbols_t *s);
// " (name+0x12)" for an address inside one of the functions, otherwise "".
const char *elf_symbol_note(const elf_symbols_t *s, uint32_t addr, char *buf, size_t len);
// The function or variable addr is in, with addr's offset into it; NULL if none.
const char *elf_symbol_at(const elf_symbols_t *s, uint32_t addr, uint32_t *offset);
bool elf_symbol_find(const elf_symbols_t *s, const char *name, uint32_t *addr, uint32_t *size, bool *func);
// The start and size of the function addr is in; false if none.
bool elf_function_at(const elf_symbols_t *s, uint32_t addr, uint32_t *start, uint32_t *size);
// The name of the function addr is in; NULL if none.
const char *elf_function_name(const elf_symbols_t *s, uint32_t addr);
// The .debug_frame entry for the code at addr, as where its CIE and its FDE start in s->frame;
// false if no entry covers addr.
bool elf_frame_entry(const elf_symbols_t *s, uint32_t addr, uint32_t *cie, uint32_t *fde);
