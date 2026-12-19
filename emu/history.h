#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "emu.h"

// Execution history, the instructions each core ran last: a core writes a record each time it
// starts on a stretch of code, and the records are made into runs of instructions that follow one
// another in memory, where runs that come again and again are kept once with a count.

// How many records a core can write between two calls of history_drain.
#define HISTORY_STAGE 4096

// A record's first word is the address the core is about to run from, which is even, or one of
// these.
#define HISTORY_TAKEN(n) (1u | (uint32_t)(n) << 8)
#define HISTORY_RETURN(n) (3u | (uint32_t)(n) << 8)
#define HISTORY_RESET 5u

extern bool history_on;

// With c->hist set: an address the core starts running from with how many instructions it has run
// so far, a core reset with that count, or an exception taken or returned from, which belongs
// where the next address is.
static inline void history_note(cpu_t *c, uint32_t word, uint32_t insns)
{
    uint32_t *r = c->hist + 2 * (c->hist_n++ & (HISTORY_STAGE - 1));
    r[0] = word;
    r[1] = insns;
}

// Takes in the records a core has written, which a core that runs needs before it has written
// HISTORY_STAGE more of them.
void history_drain(cpu_t *c);
// Gives the cores of a new machine somewhere to write records, when history is on.
void history_attach(chip_t *m);
// history on|off|clear and history [N] [core K] [write|full], with the machine's lock held: word
// holds the n words before the file that write and full take, and out gets the answer or what
// was wrong.
bool history_command(int n, char **word, const char *file, char *out, size_t len);
