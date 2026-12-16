#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "picocalc-sim/sim.h"
#include "terminal.h"

// The lines are a ring: the oldest kept at `head`, the screen the last TERM_ROWS of `count`. The
// cursor's column reaches TERM_COLS when a character has just filled the last one, so the line
// wraps only once another arrives, as on a VT100.

struct term {
    pthread_mutex_t lock;
    int port;
    term_cell_t lines[TERM_HISTORY][TERM_COLS];
    unsigned head, count, generation;
    uint64_t first;
    unsigned cx, cy, saved_cx, saved_cy;
    uint8_t fg, bg, attr;
    bool cursor_on, ready;
    int state;
    unsigned params[16], nparams, utf8_left;
    bool private_mode, osc_esc;
    // The reply to a cursor position report, sent once the lock is let go.
    char reply[32];
};

enum { GROUND, ESCAPE, CSI, OSC, SKIP_UTF8 };

static term_t terms[PICOCALC_SIM_PORTS] = {
    {.lock = PTHREAD_MUTEX_INITIALIZER, .port = PICOCALC_SIM_PORT_USB},
    {.lock = PTHREAD_MUTEX_INITIALIZER, .port = PICOCALC_SIM_PORT_UART0},
    {.lock = PTHREAD_MUTEX_INITIALIZER, .port = PICOCALC_SIM_PORT_UART1},
};

term_t *term_port(int port)
{
    return &terms[port];
}

static term_cell_t *row(term_t *t, unsigned y)
{
    return t->lines[(t->head + t->count - TERM_ROWS + y) % TERM_HISTORY];
}

static term_cell_t blank(term_t *t)
{
    return (term_cell_t){' ', t->fg, t->bg, 0};
}

static void clear_cells(term_t *t, term_cell_t *c, unsigned n)
{
    term_cell_t b = blank(t);
    for (unsigned i = 0; i < n; i++)
        c[i] = b;
}

// The screen moves down a line, its top one going into the history.
static void scroll(term_t *t)
{
    if (t->count < TERM_HISTORY) {
        t->count++;
    } else {
        t->head = (t->head + 1) % TERM_HISTORY;
        t->first++;
    }
    clear_cells(t, row(t, TERM_ROWS - 1), TERM_COLS);
}

static void line_feed(term_t *t)
{
    if (t->cy + 1 < TERM_ROWS)
        t->cy++;
    else
        scroll(t);
}

static void put(term_t *t, char ch)
{
    if (t->cx >= TERM_COLS) {
        row(t, t->cy)[TERM_COLS - 1].attr |= TERM_WRAPPED;
        t->cx = 0;
        line_feed(t);
    }
    row(t, t->cy)[t->cx++] = (term_cell_t){ch, t->fg, t->bg, t->attr};
}

static unsigned param(term_t *t, unsigned i, unsigned dflt)
{
    return i < t->nparams && t->params[i] ? t->params[i] : dflt;
}

static unsigned clamp(unsigned v, unsigned max)
{
    return v > max ? max : v;
}

static void sgr(term_t *t)
{
    if (!t->nparams)
        t->nparams = 1, t->params[0] = 0;
    for (unsigned i = 0; i < t->nparams; i++) {
        unsigned p = t->params[i];
        if (p == 0)
            t->fg = t->bg = TERM_DEFAULT, t->attr = 0;
        else if (p == 1)
            t->attr |= TERM_BOLD;
        else if (p == 4)
            t->attr |= TERM_UNDERLINE;
        else if (p == 7)
            t->attr |= TERM_INVERSE;
        else if (p == 22)
            t->attr &= (uint8_t)~TERM_BOLD;
        else if (p == 24)
            t->attr &= (uint8_t)~TERM_UNDERLINE;
        else if (p == 27)
            t->attr &= (uint8_t)~TERM_INVERSE;
        else if (p >= 30 && p <= 37)
            t->fg = (uint8_t)(p - 30);
        else if (p == 39)
            t->fg = TERM_DEFAULT;
        else if (p >= 40 && p <= 47)
            t->bg = (uint8_t)(p - 40);
        else if (p == 49)
            t->bg = TERM_DEFAULT;
        else if (p >= 90 && p <= 97)
            t->fg = (uint8_t)(p - 90 + 8);
        else if (p >= 100 && p <= 107)
            t->bg = (uint8_t)(p - 100 + 8);
        // 256-colour and RGB forms name a colour these 16 cannot show; their arguments are skipped.
        else if ((p == 38 || p == 48) && i + 1 < t->nparams)
            i += t->params[i + 1] == 5 ? 2 : 4;
    }
}

static void reset(term_t *t)
{
    t->first += t->count;
    t->head = 0;
    t->count = TERM_ROWS;
    t->fg = t->bg = TERM_DEFAULT;
    t->attr = 0;
    for (unsigned y = 0; y < TERM_ROWS; y++)
        clear_cells(t, row(t, y), TERM_COLS);
    t->cx = t->cy = t->saved_cx = t->saved_cy = 0;
    t->cursor_on = true;
}

static void csi(term_t *t, char final)
{
    unsigned n = param(t, 0, 1);
    term_cell_t *r = row(t, t->cy);
    unsigned x = clamp(t->cx, TERM_COLS - 1);
    if (t->private_mode) {
        if ((final == 'h' || final == 'l') && param(t, 0, 0) == 25)
            t->cursor_on = final == 'h';
        return;
    }
    switch (final) {
    case 'A': t->cy = t->cy >= n ? t->cy - n : 0; break;
    case 'B': t->cy = clamp(t->cy + n, TERM_ROWS - 1); break;
    case 'C': t->cx = clamp(x + n, TERM_COLS - 1); break;
    case 'D': t->cx = x >= n ? x - n : 0; break;
    case 'E': t->cy = clamp(t->cy + n, TERM_ROWS - 1), t->cx = 0; break;
    case 'F': t->cy = t->cy >= n ? t->cy - n : 0, t->cx = 0; break;
    case 'G': t->cx = clamp(n - 1, TERM_COLS - 1); break;
    case 'd': t->cy = clamp(n - 1, TERM_ROWS - 1); break;
    case 'H':
    case 'f':
        t->cy = clamp(param(t, 0, 1) - 1, TERM_ROWS - 1);
        t->cx = clamp(param(t, 1, 1) - 1, TERM_COLS - 1);
        break;
    case 'J': {
        unsigned how = param(t, 0, 0);
        if (how == 0) {
            clear_cells(t, r + x, TERM_COLS - x);
            for (unsigned y = t->cy + 1; y < TERM_ROWS; y++)
                clear_cells(t, row(t, y), TERM_COLS);
        } else if (how == 1) {
            for (unsigned y = 0; y < t->cy; y++)
                clear_cells(t, row(t, y), TERM_COLS);
            clear_cells(t, r, x + 1);
        } else {
            for (unsigned y = 0; y < TERM_ROWS; y++)
                clear_cells(t, row(t, y), TERM_COLS);
        }
        break;
    }
    case 'K': {
        unsigned how = param(t, 0, 0);
        if (how == 0)
            clear_cells(t, r + x, TERM_COLS - x);
        else if (how == 1)
            clear_cells(t, r, x + 1);
        else
            clear_cells(t, r, TERM_COLS);
        break;
    }
    case 'P':
        n = clamp(n, TERM_COLS - x);
        memmove(r + x, r + x + n, (TERM_COLS - x - n) * sizeof(*r));
        clear_cells(t, r + TERM_COLS - n, n);
        break;
    case '@':
        n = clamp(n, TERM_COLS - x);
        memmove(r + x + n, r + x, (TERM_COLS - x - n) * sizeof(*r));
        clear_cells(t, r + x, n);
        break;
    case 'X': clear_cells(t, r + x, clamp(n, TERM_COLS - x)); break;
    case 'L':
    case 'M': {
        n = clamp(n, TERM_ROWS - t->cy);
        term_cell_t tmp[TERM_ROWS][TERM_COLS];
        for (unsigned y = t->cy; y < TERM_ROWS; y++)
            memcpy(tmp[y], row(t, y), sizeof(tmp[y]));
        for (unsigned y = t->cy; y < TERM_ROWS; y++) {
            unsigned from = final == 'L' ? y - n : y + n;
            if ((final == 'L' && y < t->cy + n) || (final == 'M' && from >= TERM_ROWS))
                clear_cells(t, row(t, y), TERM_COLS);
            else
                memcpy(row(t, y), tmp[from], sizeof(tmp[from]));
        }
        break;
    }
    case 'm': sgr(t); break;
    case 's': t->saved_cx = t->cx, t->saved_cy = t->cy; break;
    case 'u': t->cx = t->saved_cx, t->cy = t->saved_cy; break;
    case 'n':
        if (param(t, 0, 0) == 6)
            snprintf(t->reply, sizeof(t->reply), "\x1b[%u;%uR", t->cy + 1, clamp(t->cx, TERM_COLS - 1) + 1);
        break;
    default: break;
    }
}

static void byte(term_t *t, uint8_t b)
{
    switch (t->state) {
    case ESCAPE:
        t->state = GROUND;
        if (b == '[') {
            t->state = CSI;
            t->nparams = 0;
            t->params[0] = 0;
            t->private_mode = false;
        } else if (b == ']') {
            t->state = OSC;
            t->osc_esc = false;
        } else if (b == '7') {
            t->saved_cx = t->cx, t->saved_cy = t->cy;
        } else if (b == '8') {
            t->cx = t->saved_cx, t->cy = t->saved_cy;
        } else if (b == 'c') {
            reset(t);
        } else if (b == 'M') {
            t->cy = t->cy ? t->cy - 1 : 0;
        }
        return;
    case CSI:
        if (b >= '0' && b <= '9') {
            if (!t->nparams)
                t->nparams = 1;
            t->params[t->nparams - 1] = t->params[t->nparams - 1] * 10 + (b - '0');
        } else if (b == ';') {
            if (!t->nparams)
                t->nparams = 1;
            if (t->nparams < 16)
                t->params[t->nparams++] = 0;
        } else if (b == '?' || b == '>' || b == '=') {
            t->private_mode = true;
        } else if (b >= 0x40 && b <= 0x7e) {
            t->state = GROUND;
            csi(t, (char)b);
        } else if (b < 0x20 || b > 0x7e) {
            t->state = GROUND;
        }
        return;
    case OSC:
        // Titles and the like run to BEL or ESC backslash and are not shown.
        if (b == 7 || (t->osc_esc && b == '\\'))
            t->state = GROUND;
        t->osc_esc = b == 0x1b;
        return;
    case SKIP_UTF8:
        if ((b & 0xc0) == 0x80 && --t->utf8_left)
            return;
        t->state = GROUND;
        if ((b & 0xc0) == 0x80)
            return;
        break;
    default: break;
    }
    switch (b) {
    case 0x1b: t->state = ESCAPE; break;
    case '\r': t->cx = 0; break;
    case '\n':
    case 0x0b:
    case 0x0c: line_feed(t); break;
    case '\b':
        t->cx = clamp(t->cx, TERM_COLS - 1);
        if (t->cx)
            t->cx--;
        break;
    case '\t': t->cx = clamp((t->cx / 8 + 1) * 8, TERM_COLS - 1); break;
    default:
        if (b >= 0x20 && b < 0x7f) {
            put(t, (char)b);
        } else if (b >= 0xc0 && b < 0xf8) {
            // A character beyond ASCII shows as one '?', its continuation bytes skipped.
            put(t, '?');
            t->state = SKIP_UTF8;
            t->utf8_left = b >= 0xf0 ? 3 : b >= 0xe0 ? 2 : 1;
        }
        break;
    }
}

// The cells start out blank rather than zero, which would be black NULs.
static void take_lock(term_t *t)
{
    pthread_mutex_lock(&t->lock);
    if (!t->ready) {
        reset(t);
        t->ready = true;
    }
}

// Each port's far end, where a terminal's own replies go as typing would.
size_t term_port_send(int port, const uint8_t *data, size_t len)
{
    if (port == PICOCALC_SIM_PORT_USB)
        return picocalc_sim_usb_serial_send(data, len);
    return picocalc_sim_uart_send(port - PICOCALC_SIM_PORT_UART0, data, len);
}

void term_feed(term_t *t, const uint8_t *data, size_t len)
{
    take_lock(t);
    for (size_t i = 0; i < len; i++)
        byte(t, data[i]);
    t->generation++;
    char out[sizeof(t->reply)];
    snprintf(out, sizeof(out), "%s", t->reply);
    t->reply[0] = 0;
    pthread_mutex_unlock(&t->lock);
    if (out[0])
        term_port_send(t->port, (const uint8_t *)out, strlen(out));
}

void term_clear(term_t *t)
{
    take_lock(t);
    reset(t);
    t->state = GROUND;
    t->generation++;
    pthread_mutex_unlock(&t->lock);
}

void term_lock(term_t *t)
{
    take_lock(t);
}

void term_unlock(term_t *t)
{
    pthread_mutex_unlock(&t->lock);
}

unsigned term_count(term_t *t)
{
    return t->count;
}

const term_cell_t *term_line(term_t *t, unsigned i)
{
    return t->lines[(t->head + i) % TERM_HISTORY];
}

uint64_t term_first(term_t *t)
{
    return t->first;
}

void term_cursor(term_t *t, unsigned *line, unsigned *col, bool *visible)
{
    *line = t->count - TERM_ROWS + t->cy;
    *col = clamp(t->cx, TERM_COLS - 1);
    *visible = t->cursor_on;
}

unsigned term_generation(term_t *t)
{
    return t->generation;
}

size_t term_key_bytes(int key, bool ctrl, uint8_t *out, size_t cap)
{
    static const char *const seq[] = {"\x1b[A", "\x1b[B", "\x1b[C", "\x1b[D", "\x1b[H",
                                      "\x1b[F", "\x1b[2~", "\x1b[3~", "\x1b[5~", "\x1b[6~"};
    if (key >= TERM_KEY_UP && key <= TERM_KEY_PAGE_DOWN) {
        const char *s = seq[key - TERM_KEY_UP];
        size_t n = strlen(s) < cap ? strlen(s) : cap;
        memcpy(out, s, n);
        return n;
    }
    if (!cap || key < 0 || key > 0x7f)
        return 0;
    // Ctrl with a letter or one of @[\]^_ gives the control code below it.
    if (ctrl && key >= 'a' && key <= 'z')
        key -= 'a' - 'A';
    if (ctrl && key >= '@' && key <= '_')
        key &= 0x1f;
    out[0] = (uint8_t)key;
    return 1;
}
