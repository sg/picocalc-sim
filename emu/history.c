#include "history.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chip.h"
#include "debug.h"
#include "disasm.h"
#include "elf.h"
#include "picocalc-sim/debugger.h"
#include "picocalc-sim/sim.h"

// Entries kept for each core.
#define RING (1u << 20)
// The most entries that can be counted as one thing repeating.
#define MAX_PERIOD 256
#define SEEN 1024
#define ENDS 4096
#define WAITING 4
// The most pieces that one turn of a loop can be made of for the drain's shortcut.
#define MAX_PATTERN 256
// More instructions between two records than a core runs without writing one, which is at most a
// block of them: what such a count covers is marked as not recorded.
#define TOO_MANY (1u << 16)
// How many instructions history full writes for each core when it is given no number.
#define FULL_LINES 1000000u

bool history_on;

// An entry is a run of b instructions from the even address a, or has one of these kinds in a.
enum { K_TAKEN, K_RETURN, K_RESET, K_REPEAT, K_GAP, K_RESTART };
#define KIND(a) ((a) >> 1 & 0x7f)
#define ARG(a) ((a) >> 8)
#define MARK(kind, arg) (1u | (uint32_t)(kind) << 1 | (uint32_t)(arg) << 8)
// For K_GAP, in b.
enum { GAP_OFF, GAP_LOST };

typedef struct {
    uint32_t a, b;
} ent_t;

typedef struct {
    uint32_t pc, n;
} piece_t;

// What a core's entries and the run being put together look like after a count went up, but for
// the count itself.
typedef struct {
    bool ok;
    uint64_t tail, head, at;
    uint32_t count, open_pc, open_len, last_pc, last_len, cur_pc;
    ent_t above[2];
} shape_t;

typedef struct {
    uint32_t *stage;
    uint32_t drained;
    // The last address record, whose instructions are counted when the next one comes.
    bool cur_valid;
    uint32_t cur_pc, cur_insns;
    // Exceptions taken and returned from since then, which come after those instructions.
    uint32_t wait[WAITING];
    int nwait;
    // The run being put together, and the last piece added to it.
    uint32_t open_pc, open_len, last_pc, last_len;
    // The core's count of instructions when its records were last taken in.
    uint32_t insns;
    ent_t *ring;
    // Entries head up to tail are kept, each at its number modulo RING.
    uint64_t head, tail;
    // For each entry kept, a checksum of the entries up to it, from which the checksum of any
    // stretch of them comes without reading the stretch.
    uint32_t *sum;
    // Where an entry like the one hashed here was last put, plus one.
    uint64_t seen[SEEN];

    // The shortcut for a loop: once two turns one after the other have each added one to the same
    // count and left the rest as it was, the pieces of a turn are kept as a pattern, and while the
    // pieces that come are those again, each turn only adds one to the count.
    bool bumped, fast;
    uint64_t bump_at;
    shape_t mark;
    // The pieces since a count last went up, at most MAX_PATTERN of them, and how many there were.
    piece_t log[MAX_PATTERN], pattern[MAX_PATTERN];
    uint32_t since, npattern;
    // In the shortcut: pieces of the pattern seen this turn, and instructions seen of the next one
    // where it came in parts that follow one another in memory.
    uint32_t pos, part;
    // Turns in a row that left the shortcut before their end.
    uint32_t fails;
} core_t;

// The address after len instructions from pc, for code that does not change.
typedef struct {
    uint32_t pc, len, end, gen;
} end_t;

static struct {
    core_t core[2];
    end_t ends[ENDS];
    // Powers of SUM_BY, for the checksum of a stretch of entries.
    uint32_t power[MAX_PERIOD + 2];
    // Set by PICOCALC_SIM_HISTORY_PLAIN for a test: repeats are not counted.
    bool plain;
} H;

static inline ent_t *at(core_t *h, uint64_t i)
{
    return &h->ring[i & (RING - 1)];
}

static inline bool is_kind(ent_t e, unsigned kind)
{
    return (e.a & 0xff) == MARK(kind, 0);
}

static inline bool is_repeat(ent_t e)
{
    return is_kind(e, K_REPEAT);
}

// ---------------------------------------------------------------------------------------------
// Entries, with repeats counted

#define SUM_BY 0x01000193u

static inline uint32_t mix(ent_t e)
{
    return e.a * 0x9e3779b1u ^ e.b * 0x85ebca6bu;
}

static inline uint64_t *seen_slot(core_t *h, ent_t e)
{
    return &h->seen[mix(e) >> 22];
}

// Works out the checksums again from entry i on, after it changed.
static void sums(core_t *h, uint64_t i)
{
    for (; i < h->tail; i++)
        h->sum[i & (RING - 1)] = (i ? h->sum[(i - 1) & (RING - 1)] * SUM_BY : 0) + mix(*at(h, i));
}

// The checksum of the n entries from i, which needs the entry before i to be one that is kept.
static inline uint32_t sum_of(core_t *h, uint64_t i, unsigned n)
{
    return h->sum[(i + n - 1) & (RING - 1)] - h->sum[(i - 1) & (RING - 1)] * H.power[n];
}

// Whether the n entries from x are those from y, with any repeat among them counting entries that
// are among them too.
static bool same(core_t *h, uint64_t x, uint64_t y, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        ent_t e = *at(h, x + i), f = *at(h, y + i);
        if (e.a != f.a || e.b != f.b || (is_repeat(e) && ARG(e.a) > i))
            return false;
    }
    return true;
}

// Returns whether the newest entry ended something that has just come a second time, or again
// after a count of it, which is then counted in place of being kept.
static bool fold(core_t *h)
{
    uint64_t last = h->tail - 1;
    ent_t e = *at(h, last);
    uint64_t *slot = seen_slot(h, e), prev = *slot;
    *slot = last + 1;
    if (H.plain || !prev || prev > last || prev - 1 < h->head)
        return false;
    prev--;
    uint64_t d = last - prev;
    if (d > MAX_PERIOD + 1)
        return false;
    // prev is the last of d - 1 entries with their count after them, and the newest d - 1 are those again.
    ent_t *count = at(h, prev + 1);
    // The checksums say at once that two stretches differ, which they do most times this is tried.
    if (d >= 2 && count->a == MARK(K_REPEAT, d - 1) && count->b != UINT32_MAX && prev + 2 > h->head + d &&
        sum_of(h, prev + 2, (unsigned)d - 1) == sum_of(h, prev + 2 - d, (unsigned)d - 1) &&
        same(h, prev + 2, prev + 2 - d, (unsigned)d - 1)) {
        count->b++;
        h->tail = prev + 2;
        sums(h, prev + 1);
        *slot = prev + 1;
        h->bumped = true;
        h->bump_at = prev + 1;
        return true;
    }
    if (d <= MAX_PERIOD && last + 1 > h->head + 2 * d &&
        sum_of(h, last + 1 - d, (unsigned)d) == sum_of(h, last + 1 - 2 * d, (unsigned)d) &&
        same(h, last + 1 - d, last + 1 - 2 * d, (unsigned)d)) {
        h->tail = last + 1 - d;
        *at(h, h->tail++) = (ent_t){MARK(K_REPEAT, d), 1};
        sums(h, h->tail - 1);
        *slot = prev + 1;
        return true;
    }
    return false;
}

static void add(core_t *h, ent_t e)
{
    // A count at the end cannot grow once another entry follows it, so it can now be the end of
    // something longer that repeats.
    while (h->tail > h->head && is_repeat(*at(h, h->tail - 1)) && fold(h))
        ;
    if (h->tail - h->head == RING)
        h->head++;
    *at(h, h->tail++) = e;
    sums(h, h->tail - 1);
    fold(h);
}

// ---------------------------------------------------------------------------------------------
// Records into runs

static uint16_t code16(chip_t *m, uint32_t a)
{
    const uint8_t *p = m->rpage[a >> 16];
    if (p)
        return rd16le(p + (a & 0xffff));
    bool ok = true;
    return (uint16_t)peek_read(&m->core[0], a, 2, &ok);
}

static uint32_t walk(chip_t *m, uint32_t pc, uint32_t len)
{
    while (len--)
        pc += disasm_is_32bit(code16(m, pc)) ? 4 : 2;
    return pc;
}

// The address after len instructions from pc.
static uint32_t end_of(chip_t *m, uint32_t pc, uint32_t len)
{
    const uint8_t *p = m->rpage[pc >> 16];
    bool rom = p >= m->rom && p < m->rom + ROM_SIZE;
    // Code in RAM can change with nothing to say that it has.
    if (!rom && !(p >= m->flash && p < m->flash + m->flash_size))
        return walk(m, pc, len);
    uint32_t gen = rom ? m->rom_gen : m->code_gen;
    end_t *e = &H.ends[((pc >> 1) * 0x9e3779b1u ^ len * 0x85ebca6bu) >> 20];
    if (e->pc != pc || e->len != len || e->gen != gen) {
        e->end = walk(m, pc, len);
        e->pc = pc;
        e->len = len;
        e->gen = gen;
    }
    return e->end;
}

static void commit(core_t *h)
{
    if (h->open_len)
        add(h, (ent_t){h->open_pc, h->open_len});
    h->open_len = 0;
}

// The core ran n instructions from pc, which go on the run being put together if they follow it
// in memory, and start a run if they do not or there is no machine to read code from.
static void piece(core_t *h, chip_t *m, uint32_t pc, uint32_t n)
{
    if (!n)
        return;
    h->log[h->since % MAX_PATTERN] = (piece_t){pc, n};
    h->since += h->since < 2 * MAX_PATTERN;
    // Instructions are 2 or 4 bytes, which rules most pieces out without reading any.
    bool near = (uint64_t)(pc - h->last_pc) - 2 * (uint64_t)h->last_len <= 2 * (uint64_t)h->last_len;
    if (m && h->open_len && near && h->open_len <= UINT32_MAX - n && pc == end_of(m, h->last_pc, h->last_len)) {
        h->open_len += n;
    } else {
        commit(h);
        h->open_pc = pc;
        h->open_len = n;
    }
    h->last_pc = pc;
    h->last_len = n;
}

static void marks(core_t *h)
{
    if (!h->nwait)
        return;
    // A turn of a loop with an exception in it is not one the shortcut can take.
    h->since = 2 * MAX_PATTERN;
    commit(h);
    for (int i = 0; i < h->nwait; i++)
        add(h, (ent_t){h->wait[i], 0});
    h->nwait = 0;
}

static void gap(core_t *h, uint32_t why)
{
    h->since = 2 * MAX_PATTERN;
    commit(h);
    h->nwait = 0;
    h->cur_valid = false;
    if (h->tail > h->head && !is_kind(*at(h, h->tail - 1), K_GAP) && !is_kind(*at(h, h->tail - 1), K_RESTART))
        add(h, (ent_t){MARK(K_GAP, 0), why});
}

static void record(core_t *h, chip_t *m, uint32_t word, uint32_t insns)
{
    if ((word & 1) && word != HISTORY_RESET) {
        if (h->nwait < WAITING)
            h->wait[h->nwait++] = word;
        return;
    }
    if (h->cur_valid) {
        if (insns - h->cur_insns > TOO_MANY)
            gap(h, GAP_LOST);
        else
            piece(h, m, h->cur_pc, insns - h->cur_insns);
    }
    marks(h);
    h->cur_valid = !(word & 1);
    h->cur_pc = word;
    h->cur_insns = insns;
    if (word & 1) {
        h->since = 2 * MAX_PATTERN;
        commit(h);
        // A new machine resets its cores, which its own note already says.
        if (h->tail > h->head && !is_kind(*at(h, h->tail - 1), K_RESTART))
            add(h, (ent_t){word, 0});
    }
}

static shape_t shape(core_t *h)
{
    shape_t s = {.ok = !h->nwait && h->cur_valid && h->tail - h->bump_at <= 3,
                 .tail = h->tail,
                 .head = h->head,
                 .at = h->bump_at,
                 .count = at(h, h->bump_at)->b,
                 .open_pc = h->open_pc,
                 .open_len = h->open_len,
                 .last_pc = h->last_pc,
                 .last_len = h->last_len,
                 .cur_pc = h->cur_pc};
    for (uint64_t i = h->bump_at + 1; s.ok && i < h->tail; i++)
        s.above[i - h->bump_at - 1] = *at(h, i);
    return s;
}

// A count went up while the last record was taken in: the start of the shortcut if all else is as
// it was when the same count last went up.
static void bump(core_t *h)
{
    shape_t now = shape(h), was = h->mark;
    h->mark = now;
    bool again = now.ok && was.ok && now.count == was.count + 1 && now.tail == was.tail && now.head == was.head &&
                 now.at == was.at && now.open_pc == was.open_pc && now.open_len == was.open_len &&
                 now.last_pc == was.last_pc && now.last_len == was.last_len && now.cur_pc == was.cur_pc &&
                 !memcmp(now.above, was.above, sizeof(now.above));
    if (!again)
        h->npattern = 0;
    // A pattern that turns keep leaving came from a turn unlike the others.
    else if (h->since <= MAX_PATTERN && (!h->npattern || h->fails >= 2)) {
        for (uint32_t i = 0; i < h->since; i++)
            h->pattern[i] = h->log[i];
        h->npattern = h->since;
        h->fails = 0;
    }
    h->since = 0;
    h->fast = again && h->npattern && now.count < UINT32_MAX - 1;
    h->pos = h->part = 0;
}

// Leaves the shortcut, taking in the pieces of the turn it was part-way through.
static void leave(core_t *h, chip_t *m)
{
    if (!h->fast)
        return;
    h->fast = false;
    h->fails++;
    for (uint32_t i = 0; i < h->pos; i++)
        piece(h, m, h->pattern[i].pc, h->pattern[i].n);
    if (h->part)
        piece(h, m, h->pattern[h->pos].pc, h->part);
    h->pos = h->part = 0;
}

static void take(core_t *h, chip_t *m, uint32_t word, uint32_t insns)
{
    if (h->fast) {
        const piece_t *p = &h->pattern[h->pos];
        uint32_t n = insns - h->cur_insns, left = p->n - h->part;
        // After a part of a piece, the address is already known to be where the part ended.
        bool whole = !(word & 1) && (h->part || h->cur_pc == p->pc) && n == left;
        if (whole || (!(word & 1) && !n && word == h->cur_pc) ||
            (!(word & 1) && (h->part || h->cur_pc == p->pc) && n < left && word == end_of(m, h->cur_pc, n))) {
            h->cur_pc = word;
            h->cur_insns = insns;
            h->part = whole ? 0 : h->part + n;
            if (whole && ++h->pos == h->npattern) {
                h->pos = 0;
                h->fails = 0;
                h->mark.count = ++at(h, h->mark.at)->b;
                sums(h, h->mark.at);
                if (h->mark.count >= UINT32_MAX - 1)
                    h->fast = false;
            }
            return;
        }
        leave(h, m);
    }
    h->bumped = false;
    record(h, m, word, insns);
    if (h->bumped)
        bump(h);
}

void history_drain(cpu_t *c)
{
    core_t *h = &H.core[c->id];
    if (!c->hist)
        return;
    uint32_t n = c->hist_n;
    if (n - h->drained > HISTORY_STAGE) {
        h->drained = n - HISTORY_STAGE;
        leave(h, c->m);
        gap(h, GAP_LOST);
    }
    while (h->drained != n) {
        // Most records by far are whole pieces of a loop's pattern, which this takes in with
        // nothing written but the count at the end.
        if (h->fast && !h->part) {
            const piece_t *pattern = h->pattern;
            uint32_t pos = h->pos, pc = h->cur_pc, insns = h->cur_insns, i = h->drained, turns = 0;
            uint32_t room = UINT32_MAX - 1 - h->mark.count;
            while (i != n) {
                const uint32_t *r = c->hist + 2 * (i & (HISTORY_STAGE - 1));
                if (pc != pattern[pos].pc || r[1] - insns != pattern[pos].n || (r[0] & 1))
                    break;
                pc = r[0];
                insns = r[1];
                i++;
                if (++pos == h->npattern) {
                    pos = 0;
                    if (++turns == room)
                        break;
                }
            }
            h->pos = pos;
            h->cur_pc = pc;
            h->cur_insns = insns;
            h->drained = i;
            if (turns) {
                h->fails = 0;
                h->mark.count = at(h, h->mark.at)->b += turns;
                sums(h, h->mark.at);
                if (turns == room)
                    h->fast = false;
            }
            if (i == n)
                break;
        }
        const uint32_t *r = c->hist + 2 * (h->drained & (HISTORY_STAGE - 1));
        take(h, c->m, r[0], r[1]);
        h->drained++;
    }
    h->insns = (uint32_t)c->insns;
}

// Takes in what a core has run up to the instruction it has reached, as its next record would.
static void settle(chip_t *m, int core)
{
    core_t *h = &H.core[core];
    cpu_t *c = &m->core[core];
    if (!c->hist)
        return;
    history_drain(c);
    leave(h, m);
    if (h->cur_valid) {
        piece(h, m, h->cur_pc, (uint32_t)c->insns - h->cur_insns);
        h->cur_pc = c->r[15] & ~1u;
        h->cur_insns = (uint32_t)c->insns;
    }
}

// A report reads the run being put together and the exceptions noted since as the newest entries
// and then takes them back, so that what is recorded does not depend on when it was looked at.
typedef struct {
    uint64_t head, tail;
    ent_t under[WAITING + 1];
    unsigned n;
} lent_t;

static void lend(core_t *h, lent_t *l)
{
    *l = (lent_t){.head = h->head, .tail = h->tail};
    if (!h->ring)
        return;
    ent_t e[WAITING + 1];
    if (h->open_len)
        e[l->n++] = (ent_t){h->open_pc, h->open_len};
    for (int i = 0; i < h->nwait; i++)
        e[l->n++] = (ent_t){h->wait[i], 0};
    for (unsigned i = 0; i < l->n; i++) {
        l->under[i] = *at(h, h->tail);
        if (h->tail - h->head == RING)
            h->head++;
        *at(h, h->tail++) = e[i];
    }
}

static void take_back(core_t *h, const lent_t *l)
{
    for (unsigned i = 0; i < l->n; i++)
        *at(h, l->tail + i) = l->under[i];
    h->head = l->head;
    h->tail = l->tail;
}

void history_attach(chip_t *m)
{
    memset(H.ends, 0, sizeof(H.ends));
    if (!history_on)
        return;
    for (int i = 0; i < 2; i++) {
        core_t *h = &H.core[i];
        leave(h, NULL);
        // What the machine before this one ran last ends at the count its core was last seen at.
        if (h->cur_valid)
            piece(h, NULL, h->cur_pc, h->insns - h->cur_insns);
        marks(h);
        commit(h);
        if (h->tail > h->head && !is_kind(*at(h, h->tail - 1), K_RESTART))
            add(h, (ent_t){MARK(K_RESTART, 0), 0});
        h->cur_valid = false;
        h->drained = 0;
        m->core[i].hist = h->stage;
        m->core[i].hist_n = 0;
    }
}

// ---------------------------------------------------------------------------------------------
// Listing

typedef picocalc_sim_dbg_history_row_t row_t;
typedef void (*row_fn)(void *ctx, const row_t *r);

// The oldest entry to list from: one after any count whose entries are no longer all kept.
static uint64_t oldest(core_t *h)
{
    uint64_t lo = h->head;
    for (uint64_t i = h->head; i < h->tail && i <= h->head + MAX_PERIOD; i++)
        if (is_repeat(*at(h, i)) && i - h->head < ARG(at(h, i)->a))
            lo = i + 1;
    return lo;
}

static uint64_t sat_add(uint64_t a, uint64_t b)
{
    uint64_t r;
    return __builtin_add_overflow(a, b, &r) ? UINT64_MAX : r;
}

// How many instructions the core ran for entries lo up to hi, which hold all that their counts count.
static uint64_t total(core_t *h, uint64_t lo, uint64_t hi)
{
    uint64_t before[MAX_PERIOD + 1], sum = 0;
    for (uint64_t i = lo; i < hi; i++) {
        before[(i - lo) % (MAX_PERIOD + 1)] = sum;
        ent_t e = *at(h, i);
        if (!(e.a & 1)) {
            sum = sat_add(sum, e.b);
        } else if (is_repeat(e)) {
            uint64_t once = sum - before[(i - lo - ARG(e.a)) % (MAX_PERIOD + 1)], all;
            sum = sat_add(sum, __builtin_mul_overflow(once, (uint64_t)e.b, &all) ? UINT64_MAX : all);
        }
    }
    return sum;
}

// The instruction at pc as memory holds it now into r, giving the address after it.
static uint32_t decode(chip_t *m, int core, uint32_t pc, uint8_t *it, row_t *r)
{
    bool ok = true;
    uint16_t hw1 = (uint16_t)peek_read(&m->core[core], pc, 2, &ok), hw2 = 0;
    bool wide = ok && disasm_is_32bit(hw1);
    if (wide)
        hw2 = (uint16_t)peek_read(&m->core[core], pc + 2, 2, &ok);
    r->kind = PICOCALC_SIM_HISTORY_INSN;
    r->addr = pc;
    r->times = 0;
    if (ok) {
        disasm_insn_t in;
        disasm_thumb(pc, hw1, hw2, m->rp2040 ? DISASM_V6M : 0, it, &in);
        snprintf(r->text, sizeof(r->text), "%s", in.text);
        for (char *p = r->text; *p; p++)
            if (*p == '\t')
                *p = ' ';
    } else {
        snprintf(r->text, sizeof(r->text), "(not readable now)");
    }
    elf_symbol_note(debug_symbols(), pc, r->where, sizeof(r->where));
    return pc + (wide ? 4 : 2);
}

static void note(chip_t *m, int core, ent_t e, row_t *r)
{
    char name[64];
    r->kind = PICOCALC_SIM_HISTORY_NOTE;
    r->addr = 0;
    r->times = 0;
    r->where[0] = 0;
    switch (KIND(e.a)) {
    case K_TAKEN:
        snprintf(r->text, sizeof(r->text), "-- %s taken (exception %u) --",
                 debug_exception_name(m, ARG(e.a), name, sizeof(name)), ARG(e.a));
        break;
    case K_RETURN:
        snprintf(r->text, sizeof(r->text), "-- returned from %s (exception %u) --",
                 debug_exception_name(m, ARG(e.a), name, sizeof(name)), ARG(e.a));
        break;
    case K_RESET: snprintf(r->text, sizeof(r->text), "-- core %d was reset --", core); break;
    case K_RESTART: snprintf(r->text, sizeof(r->text), "-- the machine was restarted --"); break;
    default:
        snprintf(r->text, sizeof(r->text), e.b == GAP_OFF ? "-- history was off --"
                                                         : "-- what ran here was not recorded --");
    }
}

// A row for each instruction and note of entries from up to the newest, oldest first, without the
// first skip instructions of the first entry; a repeat's count comes after its rows, and says so
// if the rows do not go back to where what repeated starts.
static void list(core_t *h, chip_t *m, int core, uint64_t from, uint32_t skip, row_fn fn, void *ctx)
{
    uint64_t n = h->tail - from;
    uint8_t *depth = calloc(n ? n : 1, 1);
    if (!depth)
        return;
    for (uint64_t i = from; i < h->tail; i++)
        if (is_repeat(*at(h, i)))
            for (uint64_t j = i - from > ARG(at(h, i)->a) ? i - ARG(at(h, i)->a) : from; j < i; j++)
                depth[j - from] += depth[j - from] < 100;
    row_t r;
    for (uint64_t i = from; i < h->tail; i++) {
        ent_t e = *at(h, i);
        r.depth = depth[i - from];
        if (!(e.a & 1)) {
            uint32_t pc = e.a, left = e.b;
            if (i == from && skip < left) {
                pc = walk(m, pc, skip);
                left -= skip;
            }
            uint8_t it = 0;
            for (; left; left--) {
                pc = decode(m, core, pc, &it, &r);
                fn(ctx, &r);
            }
        } else if (is_repeat(e)) {
            bool whole = i - from > ARG(e.a) || (i - from == ARG(e.a) && !skip);
            r.kind = PICOCALC_SIM_HISTORY_REPEAT;
            r.addr = 0;
            r.times = (uint64_t)e.b + 1;
            r.where[0] = 0;
            snprintf(r.text, sizeof(r.text), "ran %llu times%s", (unsigned long long)r.times,
                     whole ? "" : ", from before the first one listed");
            fn(ctx, &r);
        } else {
            note(m, core, e, &r);
            fn(ctx, &r);
        }
    }
    free(depth);
}

// Where to list from for the last lines instructions, and how many of the first entry's to leave out.
static uint64_t start_for(core_t *h, uint64_t lo, uint64_t lines, uint32_t *skip)
{
    uint64_t s = h->tail, have = 0;
    *skip = 0;
    while (s > lo && have < lines) {
        ent_t e = *at(h, --s);
        if (!(e.a & 1))
            have += e.b;
    }
    if (have > lines && s < h->tail && !(at(h, s)->a & 1))
        *skip = (uint32_t)(have - lines);
    return s;
}

// Text goes to a file, or else into memory that grows.
typedef struct {
    FILE *f;
    char *p;
    size_t n, cap;
} text_t;

static void emit(text_t *t, const char *fmt, ...) __attribute__((format(PICOCALC_SIM_PRINTF_FORMAT, 2, 3)));

static void emit(text_t *t, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (t->f) {
        vfprintf(t->f, fmt, ap);
    } else {
        char line[400];
        int n = vsnprintf(line, sizeof(line), fmt, ap);
        size_t len = n < 0 ? 0 : (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
        if (t->n + len + 1 > t->cap) {
            size_t cap = t->cap ? 2 * t->cap : 4096;
            char *p = realloc(t->p, cap);
            if (p) {
                t->p = p;
                t->cap = cap;
            }
        }
        if (t->n + len + 1 <= t->cap) {
            memcpy(t->p + t->n, line, len + 1);
            t->n += len;
        }
    }
    va_end(ap);
}

// One line for a row: a bar for each repeat it is part of, and a repeat's count under its bar.
static void row_text(void *ctx, const row_t *r)
{
    char bars[5] = "    ";
    int d = r->depth < 4 ? r->depth : 4;
    bool count = r->kind == PICOCALC_SIM_HISTORY_REPEAT;
    memset(bars, '|', (size_t)(count && d == 4 ? 3 : d));
    if (count)
        bars[d == 4 ? 3 : d] = '^';
    if (r->kind == PICOCALC_SIM_HISTORY_INSN)
        emit(ctx, "%s %08x  %-*s%s%s\n", bars, r->addr, r->where[0] ? 28 : 0, r->text, r->where[0] ? "  " : "",
             r->where);
    else
        emit(ctx, "%s %s\n", bars, r->text);
}

static bool has(int core)
{
    return H.core[core].ring && H.core[core].tail > oldest(&H.core[core]);
}

// The last lines instructions each chosen core ran, or all of them for 0.
static void report(text_t *t, chip_t *m, int only, uint64_t lines)
{
    for (int i = 0; i < 2; i++) {
        core_t *h = &H.core[i];
        if (only >= 0 && i != only)
            continue;
        if (!has(i)) {
            if (only >= 0)
                emit(t, "core %d: nothing is recorded.\n", i);
            continue;
        }
        uint64_t lo = oldest(h);
        uint32_t skip = 0;
        uint64_t from = lines ? start_for(h, lo, lines, &skip) : lo;
        emit(t, "core %d, the newest last; %llu instructions are kept:\n", i, (unsigned long long)total(h, lo, h->tail));
        list(h, m, i, from, skip, row_text, t);
    }
}

typedef struct {
    text_t *t;
    uint64_t skip;
} full_t;

static void full_row(full_t *f, const row_t *r)
{
    if (r->kind == PICOCALC_SIM_HISTORY_INSN)
        emit(f->t, "%08x  %-*s%s%s\n", r->addr, r->where[0] ? 28 : 0, r->text, r->where[0] ? "  " : "", r->where);
    else
        emit(f->t, "%s\n", r->text);
}

// Every instruction of entries lo up to hi in the order the core ran them, but for the first
// f->skip of them.
static void unroll(core_t *h, chip_t *m, int core, uint64_t lo, uint64_t hi, full_t *f)
{
    row_t r = {0};
    for (uint64_t i = lo; i < hi; i++) {
        ent_t e = *at(h, i);
        if (!(e.a & 1)) {
            uint32_t pc = e.a, left = e.b;
            if (f->skip >= left) {
                f->skip -= left;
                continue;
            }
            pc = walk(m, pc, (uint32_t)f->skip);
            left -= (uint32_t)f->skip;
            f->skip = 0;
            uint8_t it = 0;
            for (; left; left--) {
                pc = decode(m, core, pc, &it, &r);
                full_row(f, &r);
            }
        } else if (is_repeat(e)) {
            uint64_t first = i - ARG(e.a), once = total(h, first, i), times = e.b;
            if (!once)
                continue;
            uint64_t whole = f->skip / once < times ? f->skip / once : times;
            f->skip -= whole * once;
            for (times -= whole; times; times--)
                unroll(h, m, core, first, i, f);
        } else if (!f->skip) {
            note(m, core, e, &r);
            full_row(f, &r);
        }
    }
}

static void full(text_t *t, chip_t *m, int only, uint64_t lines)
{
    for (int i = 0; i < 2; i++) {
        core_t *h = &H.core[i];
        if (!has(i) || (only >= 0 && i != only))
            continue;
        uint64_t lo = oldest(h), all = total(h, lo, h->tail);
        full_t f = {.t = t, .skip = all > lines ? all - lines : 0};
        emit(t, "core %d, the last %llu of %llu instructions kept:\n", i, (unsigned long long)(all - f.skip),
             (unsigned long long)all);
        unroll(h, m, i, lo, h->tail, &f);
    }
}

// ---------------------------------------------------------------------------------------------
// Commands

static bool fail(char *out, size_t len, const char *fmt, const char *arg)
{
    snprintf(out, len, fmt, arg);
    return false;
}

static bool start(chip_t *m, char *out, size_t len)
{
    if (history_on) {
        snprintf(out, len, "What each core runs is already being recorded.");
        return true;
    }
    for (int i = 0; i < 2; i++) {
        core_t *h = &H.core[i];
        if (!h->ring)
            h->ring = malloc(RING * sizeof(*h->ring));
        if (!h->sum)
            h->sum = malloc(RING * sizeof(*h->sum));
        if (!h->stage)
            h->stage = malloc(HISTORY_STAGE * 2 * sizeof(*h->stage));
        if (!h->ring || !h->stage || !h->sum)
            return fail(out, len, "%s", "There is no memory for the history.");
    }
    H.power[0] = 1;
    for (int i = 1; i < MAX_PERIOD + 2; i++)
        H.power[i] = H.power[i - 1] * SUM_BY;
    const char *e = getenv("PICOCALC_SIM_HISTORY_PLAIN");
    H.plain = e && *e && *e != '0';
    for (int i = 0; i < 2; i++) {
        core_t *h = &H.core[i];
        gap(h, GAP_OFF);
        h->drained = 0;
        if (m) {
            m->core[i].hist = h->stage;
            m->core[i].hist_n = 0;
        }
    }
    history_on = true;
    // Translated code writes records only if it was made while history was on.
    if (m)
        cpu_code_changed(m);
    snprintf(out, len, "Recording what each core runs.");
    return true;
}

static void stop(chip_t *m)
{
    for (int i = 0; m && i < 2; i++) {
        settle(m, i);
        m->core[i].hist = NULL;
    }
    for (int i = 0; i < 2; i++) {
        marks(&H.core[i]);
        commit(&H.core[i]);
        H.core[i].cur_valid = false;
    }
    history_on = false;
    if (m)
        cpu_code_changed(m);
}

static void clear(chip_t *m)
{
    for (int i = 0; i < 2; i++) {
        core_t *h = &H.core[i];
        if (m)
            settle(m, i);
        h->head = h->tail = 0;
        h->open_len = 0;
        h->nwait = 0;
        memset(h->seen, 0, sizeof(h->seen));
        h->mark.ok = false;
        h->npattern = 0;
    }
}

// Copies text into out, keeping its end where it does not all fit.
static void fit(const text_t *t, char *out, size_t len)
{
    const char *p = t->p ? t->p : "";
    size_t n = t->p ? t->n : 0;
    if (n + 1 > len && len > 8) {
        const char *from = p + n - (len - 5), *line = strchr(from, '\n');
        snprintf(out, len, "...\n%s", line ? line + 1 : from);
    } else {
        snprintf(out, len, "%s", p);
    }
    // The answer is one message, which the caller ends.
    size_t end = strlen(out);
    if (end && out[end - 1] == '\n')
        out[end - 1] = 0;
}

// A listing or a file of what is recorded, as the words of a history command ask for it.
static bool report_to(chip_t *m, int n, char **word, const char *file, char *out, size_t len)
{
    bool any = has(0) || has(1);
    const char *none = history_on ? "Nothing has been recorded yet." : "Nothing is recorded: history on starts recording.";
    unsigned long lines = 0;
    int only = -1;
    const char *to = NULL;
    for (int i = 0; i < n; i++) {
        char *end = NULL;
        if ((!strcmp(word[i], "write") || !strcmp(word[i], "full")) && i == n - 1 && file[0]) {
            to = word[i];
        } else if (!strcmp(word[i], "core") && i + 1 < n && (!strcmp(word[i + 1], "0") || !strcmp(word[i + 1], "1"))) {
            only = word[++i][0] - '0';
        } else {
            unsigned long given = strtoul(word[i], &end, 10);
            if (*end || !given || lines)
                return fail(out, len, "history takes on, off, clear, a number of instructions, core 0 or core 1, "
                                      "and write or full with a file, not \"%s\".",
                            word[i]);
            lines = given;
        }
    }
    if (!any || (only >= 0 && !has(only) && !history_on))
        return fail(out, len, "%s", none);
    if (to) {
        FILE *f = fopen(file, "w");
        if (!f)
            return fail(out, len, "Cannot write %s.", file);
        text_t t = {.f = f};
        if (to[0] == 'f')
            full(&t, m, only, lines ? lines : FULL_LINES);
        else
            report(&t, m, only, lines);
        bool ok = !ferror(f);
        ok &= !fclose(f);
        if (!ok)
            return fail(out, len, "Could not write all of %s.", file);
        snprintf(out, len, to[0] == 'f' ? "Wrote the instructions in the order they ran to %s." : "Wrote the history to %s.",
                 file);
        return true;
    }
    text_t t = {0};
    report(&t, m, only, lines ? lines : 20);
    fit(&t, out, len);
    free(t.p);
    return true;
}

bool history_command(int n, char **word, const char *file, char *out, size_t len)
{
    const char *c = n ? word[0] : "";
    chip_t *m = debug_chip();
    out[0] = 0;
    if (!strcmp(c, "on") && n == 1)
        return start(m, out, len);
    if (!strcmp(c, "off") && n == 1) {
        snprintf(out, len, history_on ? "Recording stopped; what was recorded is kept." : "Nothing was being recorded.");
        stop(m);
        return true;
    }
    if (!strcmp(c, "clear") && n == 1) {
        clear(m);
        snprintf(out, len, "The history was cleared.");
        return true;
    }
    if (!m)
        return fail(out, len, "%s", "There is no machine to read the instructions from.");
    lent_t lent[2];
    for (int i = 0; i < 2; i++) {
        settle(m, i);
        lend(&H.core[i], &lent[i]);
    }
    bool ok = report_to(m, n, word, file, out, len);
    for (int i = 0; i < 2; i++)
        take_back(&H.core[i], &lent[i]);
    return ok;
}

// ---------------------------------------------------------------------------------------------
// For a frontend

void picocalc_sim_dbg_history(picocalc_sim_dbg_history_t *p)
{
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    *p = (picocalc_sim_dbg_history_t){.on = history_on};
    for (int i = 0; i < 2; i++) {
        lent_t lent;
        if (m)
            settle(m, i);
        lend(&H.core[i], &lent);
        if (has(i))
            p->kept[i] = total(&H.core[i], oldest(&H.core[i]), H.core[i].tail);
        take_back(&H.core[i], &lent);
    }
    picocalc_sim_machine_unlock();
}

typedef struct {
    row_t *out;
    int max;
    uint64_t n;
} rows_t;

static void row_keep(void *ctx, const row_t *r)
{
    rows_t *k = ctx;
    k->out[k->n++ % (uint64_t)k->max] = *r;
}

int picocalc_sim_dbg_history_rows(int core, int lines, picocalc_sim_dbg_history_row_t *out, int max)
{
    if (core < 0 || core > 1 || lines < 1 || max < 1)
        return 0;
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    rows_t k = {.out = out, .max = max};
    if (m) {
        core_t *h = &H.core[core];
        lent_t lent;
        settle(m, core);
        lend(h, &lent);
        if (has(core)) {
            uint32_t skip = 0;
            uint64_t from = start_for(h, oldest(h), (uint64_t)lines, &skip);
            list(h, m, core, from, skip, row_keep, &k);
        }
        take_back(h, &lent);
    }
    picocalc_sim_machine_unlock();
    if (k.n <= (uint64_t)max)
        return (int)k.n;
    // The rows went round the array: turn it so that the oldest one kept is first.
    int first = (int)(k.n % (uint64_t)max);
    row_t *tmp = malloc((size_t)first * sizeof(*tmp));
    if (!tmp)
        return 0;
    memcpy(tmp, out, (size_t)first * sizeof(*tmp));
    memmove(out, out + first, (size_t)(max - first) * sizeof(*out));
    memcpy(out + max - first, tmp, (size_t)first * sizeof(*tmp));
    free(tmp);
    return max;
}
