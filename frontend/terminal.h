#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// VT100-style terminals for the window: an 80 by 24 screen at the foot of the lines scrolled off
// it. Fed from the emulation thread, read from the UI's.

#define TERM_COLS 80
#define TERM_ROWS 24
#define TERM_HISTORY 2000

// Colours are ANSI 0-15; TERM_DEFAULT is the terminal's own.
enum { TERM_DEFAULT = 0xff };
// TERM_WRAPPED is set on a line's last cell when the text carried on to the next line, so copying
// can join the two again.
enum { TERM_BOLD = 1, TERM_INVERSE = 2, TERM_UNDERLINE = 4, TERM_WRAPPED = 8 };

typedef struct {
    char ch;
    uint8_t fg, bg, attr;
} term_cell_t;

// A terminal for each PICOCALC_SIM_PORT_*.
typedef struct term term_t;
term_t *term_port(int port);
// Sends to the firmware on a port; returns how many bytes it took.
size_t term_port_send(int port, const uint8_t *data, size_t len);

void term_feed(term_t *t, const uint8_t *data, size_t len);
void term_clear(term_t *t);

// Between these, term_line gives line i counting from the oldest kept, of term_count.
void term_lock(term_t *t);
void term_unlock(term_t *t);
unsigned term_count(term_t *t);
const term_cell_t *term_line(term_t *t, unsigned i);
// The number of line 0, counting every line the terminal has held, so a line keeps its number as
// older ones are dropped from the history.
uint64_t term_first(term_t *t);
// The cursor's line, in the same numbering, and column.
void term_cursor(term_t *t, unsigned *line, unsigned *col, bool *visible);
// Changes whenever anything shown does.
unsigned term_generation(term_t *t);

// What a key sends, as a terminal with VT100 cursor keys would: Enter is CR, Backspace is DEL.
size_t term_key_bytes(int key, bool ctrl, uint8_t *out, size_t cap);
enum { TERM_KEY_UP = 256, TERM_KEY_DOWN, TERM_KEY_RIGHT, TERM_KEY_LEFT, TERM_KEY_HOME, TERM_KEY_END,
       TERM_KEY_INSERT, TERM_KEY_DELETE, TERM_KEY_PAGE_UP, TERM_KEY_PAGE_DOWN };

#ifdef __cplusplus
}
#endif
