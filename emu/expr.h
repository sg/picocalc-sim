#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "emu.h"

// Expressions over a core's registers and memory, for breakpoint conditions, log messages and every
// place that takes an address. They take C's operators on unsigned 32-bit values; register names;
// core, the core's number; *x for the word at x; and byte(x), half(x) and word(x). As in C, a
// variable's name stands for its value, read at its size when that is 1, 2 or 4 bytes, and &name
// for its address; a function's name, like an array's or any other variable's of another size,
// gives its address. Numbers are decimal unless they start with 0x, except in an address, where a
// bare number is hex as the window shows addresses.

#define EXPR_MAX_OPS 64

typedef struct {
    uint8_t op, size;
    uint32_t v;
} expr_op_t;

typedef struct {
    int n;
    expr_op_t ops[EXPR_MAX_OPS];
} expr_t;

// Compiles text, looking its symbols up now; hex reads bare numbers as hex, for an address. Returns
// false with the reason in err.
bool expr_parse(const char *text, bool hex, expr_t *e, char *err, size_t errlen);
// With the machine's lock held. Returns false if it reads memory that has nothing behind it or
// that reading would change, divides by zero, or needs a core and c is NULL.
bool expr_eval(const expr_t *e, cpu_t *c, uint32_t *v);

// Where an expression's value lives when it is a register or memory, for writing a new value to.
typedef struct {
    bool reg;
    int id;
    uint32_t addr;
    int size;
} expr_place_t;
bool expr_place(const expr_t *e, cpu_t *c, expr_place_t *p);
// Reads memory as the core sees it without changing anything, at any alignment.
uint32_t expr_peek(cpu_t *c, uint32_t addr, int size, bool *ok);
// The formats a value can be shown in: u unsigned decimal, d signed decimal, x hex, c a character,
// s the string the value points to (at most 64 bytes) and f the float whose bits the value holds.
#define EXPR_FORMATS "udxcsf"
// With the machine's lock held; a string needs c.
void expr_format(cpu_t *c, uint32_t v, char fmt, char *out, size_t len);
