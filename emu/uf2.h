#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chip.h"

#define UF2_FAMILY_RP2040 0xe48bff56u
#define UF2_FAMILY_ABSOLUTE 0xe48bff57u
#define UF2_FAMILY_DATA 0xe48bff58u
#define UF2_FAMILY_RP2350_ARM_S 0xe48bff59u
#define UF2_FAMILY_RP2350_RISCV 0xe48bff5au
#define UF2_FAMILY_RP2350_ARM_NS 0xe48bff5bu

typedef struct {
    uint32_t addr;
    uint32_t family;
    uint8_t data[256];
    uint32_t len;
} uf2_block_t;

typedef struct {
    uf2_block_t *blocks;
    size_t count;
    uint32_t family;
    bool ram;
    // Blocks the file's own block counts say it should have but it lacks, as in a file a build is
    // still writing.
    size_t missing;
} uf2_file_t;

// Takes an ELF file too, as picotool does.
bool uf2_load(const char *path, uf2_file_t *out, char *err, size_t errlen);
// The file's bytes as they are, for copying onto a boot ROM's drive, or an ELF file's made into UF2
// blocks; NULL, with a reason, for anything else.
uint8_t *uf2_read_raw(const char *path, size_t *len, char *err, size_t errlen);
void uf2_free(uf2_file_t *f);
// The 32-bit word the image puts at an address.
bool uf2_read32(const uf2_file_t *f, uint32_t addr, uint32_t *v);
// The board the image was built for, from its binary info ("pico2_w" and so on), or NULL.
const char *uf2_board_hint(const uf2_file_t *f);
// Writes the image as the boot ROM's mass-storage download would; returns false with a reason.
bool uf2_program(chip_t *m, const uf2_file_t *f, char *err, size_t errlen);
