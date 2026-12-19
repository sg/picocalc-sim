#include "profile.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug.h"
#include "disasm.h"
#include "elf.h"
#include "emu.h"
#include "picocalc-sim/debugger.h"
#include "picocalc-sim/sim.h"
#include "unwind.h"

#define PLACES_MAX (1u << 20)
#define STACKS_MAX (1u << 21)
#define CHAINS_MAX (1u << 20)
#define WORDS_MAX (1u << 23)
#define FRAMES 64
#define NO_CHAIN 0xffffffffu
#define NONE 0xffffffffu
// How many clock cycles before a sample is due the core starts running one instruction at a time,
// which finds the instruction running at that moment unless it takes longer than this.
#define NEAR_CYCLES 6
#define DEFAULT_US 100

// How many samples found a core at pc, with the calls that led there when callers are recorded.
typedef struct {
    uint32_t pc, chain;
    uint64_t n;
} slot_t;

typedef struct {
    slot_t *slots;
    uint32_t cap, used;
} table_t;

// The callers of a sample, innermost first, as the return addresses in words[at] onwards.
typedef struct {
    uint32_t hash, at, len;
} chain_t;

static struct {
    bool calls;
    uint64_t period, rng;
    uint64_t next[2];
    table_t places[2], stacks[2];
    uint64_t ran[2], asleep[2], stopped[2], lost;
    uint32_t *words, nwords, cap_words;
    chain_t *chains;
    uint32_t nchains, cap_chains;
    uint32_t *index, index_cap;
} P = {.period = DEFAULT_US * PS_PER_US, .rng = 0x9e3779b97f4a7c15ull};

bool profile_on;

// ---------------------------------------------------------------------------------------------
// Counting

static uint32_t mix(uint32_t pc, uint32_t chain)
{
    return (uint32_t)((((uint64_t)chain << 32 | pc) * 0x9e3779b97f4a7c15ull) >> 32);
}

static slot_t *slot_of(table_t *t, uint32_t pc, uint32_t chain)
{
    for (uint32_t i = mix(pc, chain) & (t->cap - 1);; i = (i + 1) & (t->cap - 1)) {
        slot_t *s = &t->slots[i];
        if (!s->n || (s->pc == pc && s->chain == chain))
            return s;
    }
}

static bool grow(table_t *t, uint32_t max)
{
    uint32_t cap = t->cap ? t->cap * 2 : 1024;
    if (cap > max)
        return false;
    slot_t *fresh = calloc(cap, sizeof(*fresh)), *old = t->slots;
    if (!fresh)
        return false;
    uint32_t old_cap = t->cap;
    t->slots = fresh;
    t->cap = cap;
    for (uint32_t i = 0; i < old_cap; i++)
        if (old[i].n)
            *slot_of(t, old[i].pc, old[i].chain) = old[i];
    free(old);
    return true;
}

// Returns false when the table has no room for another place.
static bool count(table_t *t, uint32_t max, uint32_t pc, uint32_t chain, uint64_t n)
{
    bool full = t->used * 2 >= t->cap && !grow(t, max) && (!t->cap || t->used * 4 >= t->cap * 3);
    if (!t->cap)
        return false;
    slot_t *s = slot_of(t, pc, chain);
    if (!s->n) {
        if (full)
            return false;
        s->pc = pc;
        s->chain = chain;
        t->used++;
    }
    s->n += n;
    return true;
}

static bool index_grow(void)
{
    uint32_t cap = P.index_cap ? P.index_cap * 2 : 1024;
    uint32_t *fresh = calloc(cap, sizeof(*fresh));
    if (!fresh)
        return false;
    for (uint32_t id = 0; id < P.nchains; id++) {
        uint32_t i = P.chains[id].hash & (cap - 1);
        while (fresh[i])
            i = (i + 1) & (cap - 1);
        fresh[i] = id + 1;
    }
    free(P.index);
    P.index = fresh;
    P.index_cap = cap;
    return true;
}

// The id of the callers in frames 1 onwards as far as an exception's handler, whose time should
// not count for the code it interrupted.
static uint32_t chain_of(const unwind_frame_t *f, int n)
{
    uint32_t w[FRAMES], len = 0, hash = 2166136261u;
    for (int i = 1; i < n && len < FRAMES && f[i].how != UNWIND_EXCEPTION; i++) {
        w[len] = f[i].pc;
        hash = (hash ^ w[len++]) * 16777619u;
    }
    if (P.nchains * 2 >= P.index_cap && !index_grow())
        return NO_CHAIN;
    uint32_t i = hash & (P.index_cap - 1);
    for (; P.index[i]; i = (i + 1) & (P.index_cap - 1)) {
        const chain_t *c = &P.chains[P.index[i] - 1];
        if (c->hash == hash && c->len == len && !memcmp(P.words + c->at, w, len * sizeof(*w)))
            return P.index[i] - 1;
    }
    if (P.nchains == CHAINS_MAX || P.nwords + len > WORDS_MAX)
        return NO_CHAIN;
    if (P.nchains == P.cap_chains) {
        uint32_t cap = P.cap_chains ? P.cap_chains * 2 : 1024;
        chain_t *more = realloc(P.chains, cap * sizeof(*more));
        if (!more)
            return NO_CHAIN;
        P.chains = more;
        P.cap_chains = cap;
    }
    if (P.nwords + len > P.cap_words) {
        uint32_t cap = P.cap_words ? P.cap_words * 2 : 4096;
        uint32_t *more = realloc(P.words, cap * sizeof(*more));
        if (!more)
            return NO_CHAIN;
        P.words = more;
        P.cap_words = cap;
    }
    memcpy(P.words + P.nwords, w, len * sizeof(*w));
    P.chains[P.nchains] = (chain_t){hash, P.nwords, len};
    P.nwords += len;
    P.index[i] = ++P.nchains;
    return P.nchains - 1;
}

// ---------------------------------------------------------------------------------------------
// Sampling

// The time from one sample to the next, between half the period and one and a half times it.
static uint64_t gap(void)
{
    P.rng ^= P.rng << 13;
    P.rng ^= P.rng >> 7;
    P.rng ^= P.rng << 17;
    return P.period / 2 + P.rng % P.period;
}

// How many samples fall due before `to`, which are then behind.
static uint64_t due(int core, uint64_t to)
{
    uint64_t n = 0, *next = &P.next[core];
    if (*next < to && to - *next > 256 * P.period) {
        n = (to - *next) / P.period;
        *next += n * P.period;
    }
    for (; *next < to; n++)
        *next += gap();
    return n;
}

// A restart takes emulated time back to zero, which would leave the next sample far ahead.
static void settle(int core, uint64_t now)
{
    if (P.next[core] > now + 2 * P.period)
        P.next[core] = now + gap();
}

// Counts n samples at pc, with the calls that led to the registers in `from` when it is given.
static void record(chip_t *m, int core, uint32_t pc, const unwind_start_t *from, uint64_t n)
{
    if (!count(&P.places[core], PLACES_MAX, pc, 0, n))
        P.lost += n;
    if (!from)
        return;
    unwind_frame_t f[FRAMES];
    uint32_t chain = chain_of(f, unwind_calls_from(m, core, from, f, FRAMES));
    if (!count(&P.stacks[core], STACKS_MAX, pc, chain, n) || chain == NO_CHAIN)
        P.lost += n;
}

void profile_run(cpu_t *c, uint64_t target)
{
    chip_t *m = c->m;
    int core = c == &m->core[1];
    settle(core, c->t);
    while (P.next[core] < target) {
        uint64_t at = P.next[core], near = NEAR_CYCLES * m->sys_ps;
        if (at > c->t + near) {
            cpu_run(c, at - near);
            // The core has gone to sleep or been halted, which the machine deals with.
            if (c->t < at - near)
                return;
        }
        uint32_t pc = c->r[15];
        unwind_start_t from;
        if (P.calls)
            unwind_start(m, core, &from);
        while (c->t <= at) {
            uint64_t before = c->t;
            pc = c->r[15];
            if (P.calls)
                unwind_start(m, core, &from);
            cpu_run(c, before + 1);
            if (c->t == before)
                return;
        }
        uint64_t n = due(core, c->t);
        P.ran[core] += n;
        record(m, core, pc, P.calls ? &from : NULL, n);
    }
    if (c->t < target)
        cpu_run(c, target);
}

void profile_idle(cpu_t *c, uint64_t to, bool asleep)
{
    chip_t *m = c->m;
    int core = c == &m->core[1];
    settle(core, c->t);
    uint64_t n = due(core, to);
    if (!asleep) {
        P.stopped[core] += n;
    } else if (n) {
        P.asleep[core] += n;
        // The time asleep goes to the WFI or WFE the core sleeps at, which pc has moved on from.
        bool ok = true;
        uint32_t pc = c->r[15], before = peek_read(c, pc - 2, 2, &ok);
        if (ok && (before == 0xbf30 || before == 0xbf20))
            pc -= 2;
        unwind_start_t from;
        if (P.calls)
            unwind_start(m, core, &from);
        record(m, core, pc, P.calls ? &from : NULL, n);
    }
}

static uint64_t samples(int core)
{
    return P.ran[core] + P.asleep[core] + P.stopped[core];
}

static void clear(void)
{
    for (int i = 0; i < 2; i++) {
        free(P.places[i].slots);
        free(P.stacks[i].slots);
        P.places[i] = P.stacks[i] = (table_t){0};
        P.ran[i] = P.asleep[i] = P.stopped[i] = 0;
    }
    free(P.words);
    free(P.chains);
    free(P.index);
    P.words = NULL;
    P.chains = NULL;
    P.index = NULL;
    P.nwords = P.cap_words = P.nchains = P.cap_chains = P.index_cap = 0;
    P.lost = 0;
}

// ---------------------------------------------------------------------------------------------
// Reports

// A function, or a 256-byte stretch of code that no name covers, with its samples on each core:
// those found in it, and those found in it or in anything it had called.
typedef struct {
    uint32_t addr, size, hot;
    const char *name;
    uint64_t hot_n, self[2], total[2];
} fn_t;

typedef struct {
    fn_t *fn;
    uint32_t n, cap;
    uint32_t *map, map_cap;
} fns_t;

static void fns_free(fns_t *F)
{
    free(F->fn);
    free(F->map);
    memset(F, 0, sizeof(*F));
}

// The row for the code at pc, made if there is none yet; NONE when memory runs out.
static uint32_t fn_index(fns_t *F, uint32_t pc)
{
    const elf_symbols_t *s = debug_symbols();
    uint32_t start, size;
    const char *name = elf_function_at(s, pc, &start, &size) ? elf_function_name(s, pc) : NULL;
    if (!name) {
        start = pc & ~0xffu;
        size = 0x100;
    }
    // A stretch with no name may start where a function does, and is kept apart from it by bit 0.
    uint32_t key = start | (name ? 0u : 1u);
    if (F->n * 2 >= F->map_cap) {
        uint32_t cap = F->map_cap ? F->map_cap * 2 : 1024;
        uint32_t *fresh = calloc(cap, sizeof(*fresh));
        if (!fresh)
            return NONE;
        for (uint32_t k = 0; k < F->n; k++) {
            uint32_t old = F->fn[k].addr | (F->fn[k].name ? 0u : 1u), i = mix(old, 0) & (cap - 1);
            while (fresh[i])
                i = (i + 1) & (cap - 1);
            fresh[i] = k + 1;
        }
        free(F->map);
        F->map = fresh;
        F->map_cap = cap;
    }
    uint32_t i = mix(key, 0) & (F->map_cap - 1);
    for (; F->map[i]; i = (i + 1) & (F->map_cap - 1)) {
        const fn_t *f = &F->fn[F->map[i] - 1];
        if ((f->addr | (f->name ? 0u : 1u)) == key)
            return F->map[i] - 1;
    }
    if (F->n == F->cap) {
        uint32_t cap = F->cap ? F->cap * 2 : 256;
        fn_t *more = realloc(F->fn, cap * sizeof(*more));
        if (!more)
            return NONE;
        F->fn = more;
        F->cap = cap;
    }
    F->fn[F->n] = (fn_t){.addr = start, .size = size, .hot = pc, .name = name};
    F->map[i] = ++F->n;
    return F->n - 1;
}

// The address to find a caller's function by: a return address follows its call, which may be the
// function's last instruction.
static uint32_t caller_addr(uint32_t ra)
{
    return ra - 2;
}

// Builds the rows from the samples; false when memory runs out.
static bool gather(fns_t *F)
{
    memset(F, 0, sizeof(*F));
    for (int core = 0; core < 2; core++)
        for (uint32_t i = 0; i < P.places[core].cap; i++) {
            const slot_t *sl = &P.places[core].slots[i];
            if (!sl->n)
                continue;
            uint32_t k = fn_index(F, sl->pc);
            if (k == NONE)
                return false;
            fn_t *f = &F->fn[k];
            f->self[core] += sl->n;
            if (sl->n > f->hot_n) {
                f->hot_n = sl->n;
                f->hot = sl->pc;
            }
        }
    if (!P.calls) {
        for (uint32_t k = 0; k < F->n; k++)
            memcpy(F->fn[k].total, F->fn[k].self, sizeof(F->fn[k].total));
        return true;
    }
    // Each chain's functions, once each, so that a function that called itself counts a sample once.
    uint32_t *first = malloc(((size_t)P.nchains + 1) * sizeof(*first));
    uint32_t *set = malloc(((size_t)P.nwords + 1) * sizeof(*set)), nset = 0;
    uint64_t *weight = calloc((size_t)P.nchains * 2 + 1, sizeof(*weight));
    bool ok = first && set && weight;
    for (uint32_t ch = 0; ok && ch < P.nchains; ch++) {
        first[ch] = nset;
        const chain_t *c = &P.chains[ch];
        for (uint32_t j = 0; ok && j < c->len; j++) {
            uint32_t k = fn_index(F, caller_addr(P.words[c->at + j]));
            bool seen = false;
            for (uint32_t q = first[ch]; q < nset && !seen; q++)
                seen = set[q] == k;
            if (!seen)
                set[nset++] = k;
            ok = k != NONE;
        }
    }
    if (ok)
        first[P.nchains] = nset;
    for (int core = 0; ok && core < 2; core++)
        for (uint32_t i = 0; ok && i < P.stacks[core].cap; i++) {
            const slot_t *sl = &P.stacks[core].slots[i];
            if (!sl->n)
                continue;
            uint32_t k = fn_index(F, sl->pc);
            if (k == NONE) {
                ok = false;
                break;
            }
            bool seen = false;
            if (sl->chain != NO_CHAIN) {
                weight[(size_t)sl->chain * 2 + core] += sl->n;
                for (uint32_t q = first[sl->chain]; q < first[sl->chain + 1] && !seen; q++)
                    seen = set[q] == k;
            }
            if (!seen)
                F->fn[k].total[core] += sl->n;
        }
    for (uint32_t ch = 0; ok && ch < P.nchains; ch++)
        for (int core = 0; core < 2; core++)
            if (weight[(size_t)ch * 2 + core])
                for (uint32_t q = first[ch]; q < first[ch + 1]; q++)
                    F->fn[set[q]].total[core] += weight[(size_t)ch * 2 + core];
    free(first);
    free(set);
    free(weight);
    return ok;
}

static int order_core;

static int by_self(const void *a, const void *b)
{
    const fn_t *x = a, *y = b;
    uint64_t sx = order_core < 0 ? x->self[0] + x->self[1] : x->self[order_core];
    uint64_t sy = order_core < 0 ? y->self[0] + y->self[1] : y->self[order_core];
    uint64_t tx = order_core < 0 ? x->total[0] + x->total[1] : x->total[order_core];
    uint64_t ty = order_core < 0 ? y->total[0] + y->total[1] : y->total[order_core];
    if (sx != sy)
        return sx < sy ? 1 : -1;
    if (tx != ty)
        return tx < ty ? 1 : -1;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static int by_count(const void *a, const void *b)
{
    const slot_t *x = a, *y = b;
    if (x->n != y->n)
        return x->n < y->n ? 1 : -1;
    return x->pc < y->pc ? -1 : x->pc > y->pc;
}

static const char *fn_name(const fn_t *f, char *buf, size_t len)
{
    if (f->name)
        snprintf(buf, len, "%s", f->name);
    else
        snprintf(buf, len, "%08x-%08x", f->addr, f->addr + f->size - 1);
    return buf;
}

// The instruction at pc as memory holds it now, or "" where it cannot be read.
static const char *insn_text(int core, uint32_t pc, char *buf, size_t len)
{
    chip_t *m = debug_chip();
    bool ok = m != NULL;
    uint16_t hw1 = ok ? (uint16_t)peek_read(&m->core[core], pc, 2, &ok) : 0, hw2 = 0;
    if (ok && disasm_is_32bit(hw1))
        hw2 = (uint16_t)peek_read(&m->core[core], pc + 2, 2, &ok);
    buf[0] = 0;
    if (!ok)
        return buf;
    disasm_insn_t in;
    uint8_t it = 0;
    disasm_thumb(pc, hw1, hw2, m->rp2040 ? DISASM_V6M : 0, &it, &in);
    snprintf(buf, len, "%s", in.text);
    for (char *p = buf; *p; p++)
        if (*p == '\t')
            *p = ' ';
    return buf;
}

// Text goes to a file, or else into a buffer as far as it fits.
typedef struct {
    FILE *f;
    char *out;
    size_t len, at;
} sink_t;

static void emit(sink_t *k, const char *fmt, ...) __attribute__((format(PICOCALC_SIM_PRINTF_FORMAT, 2, 3)));

static void emit(sink_t *k, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (k->f) {
        vfprintf(k->f, fmt, ap);
    } else if (k->at + 1 < k->len) {
        int n = vsnprintf(k->out + k->at, k->len - k->at, fmt, ap);
        if (n > 0)
            k->at = (size_t)n < k->len - k->at ? k->at + (size_t)n : k->len - 1;
    }
    va_end(ap);
}

static double share(uint64_t n, uint64_t of)
{
    return of ? 100.0 * (double)n / (double)of : 0.0;
}

// The summary and each core's functions, the `top` with the most samples in them, or all of them
// and the instructions with the most samples for a file.
static void report(sink_t *k, uint32_t top, bool everything)
{
    emit(k, "Profile: a sample every %llu us of emulated time%s, %s.\n", (unsigned long long)(P.period / PS_PER_US),
         P.calls ? " with callers" : "", profile_on ? "sampling" : "not sampling");
    if (!samples(0) && !samples(1)) {
        emit(k, "No samples have been taken.\n");
        return;
    }
    fns_t F;
    if (!gather(&F)) {
        fns_free(&F);
        emit(k, "There is not enough memory to make the report.\n");
        return;
    }
    for (int core = 0; core < 2; core++) {
        uint64_t all = samples(core);
        if (!all)
            continue;
        double seconds = (double)all * (double)P.period / 1e12;
        emit(k, "Core %d: %.3f s sampled: %.1f%% running code, %.1f%% asleep", core, seconds,
             share(P.ran[core], all), share(P.asleep[core], all));
        if (P.stopped[core])
            emit(k, ", %.1f%% held stopped", share(P.stopped[core], all));
        emit(k, ".\n");
        if (!P.ran[core] && !P.asleep[core])
            continue;
        order_core = core;
        qsort(F.fn, F.n, sizeof(*F.fn), by_self);
        emit(k, P.calls ? "    self  with calls       ms  function\n" : "    self       ms  function\n");
        uint32_t shown = 0;
        for (uint32_t i = 0; i < F.n && (everything || shown < top); i++) {
            const fn_t *f = &F.fn[i];
            if (!f->self[core] && !f->total[core])
                continue;
            char name[128];
            double ms = (double)f->self[core] * (double)P.period / 1e9;
            if (P.calls)
                emit(k, " %6.2f%%    %6.2f%% %8.1f  %s\n", share(f->self[core], all), share(f->total[core], all), ms,
                     fn_name(f, name, sizeof(name)));
            else
                emit(k, " %6.2f%% %8.1f  %s\n", share(f->self[core], all), ms, fn_name(f, name, sizeof(name)));
            shown++;
        }
        if (!everything)
            continue;
        const table_t *t = &P.places[core];
        slot_t *hot = malloc(((size_t)t->used + 1) * sizeof(*hot));
        if (!hot)
            continue;
        uint32_t n = 0;
        for (uint32_t i = 0; i < t->cap; i++)
            if (t->slots[i].n)
                hot[n++] = t->slots[i];
        qsort(hot, n, sizeof(*hot), by_count);
        emit(k, "Core %d: the instructions with the most samples.\n", core);
        for (uint32_t i = 0; i < n && i < 40; i++) {
            char at[160], text[100];
            emit(k, " %6.2f%%  %08x  %-28s%s\n", share(hot[i].n, all), hot[i].pc,
                 insn_text(core, hot[i].pc, text, sizeof(text)),
                 elf_symbol_note(debug_symbols(), hot[i].pc, at, sizeof(at)));
        }
        free(hot);
    }
    if (P.lost)
        emit(k, "%llu samples were not kept in full: there was no room for more places or callers.\n",
             (unsigned long long)P.lost);
    fns_free(&F);
}

static void frame_name(FILE *f, uint32_t addr)
{
    const char *name = elf_function_name(debug_symbols(), addr);
    if (name)
        fprintf(f, ";%s", name);
    else
        fprintf(f, ";0x%08x", addr & ~0xffu);
}

// One line for each leaf function and callers that samples found, outermost caller first, with how
// many samples, as flame graph tools read them.
static bool folded(FILE *f)
{
    const elf_symbols_t *s = debug_symbols();
    bool ok = true;
    for (int core = 0; core < 2; core++) {
        table_t lines = {0};
        const table_t *t = &P.stacks[core];
        for (uint32_t i = 0; i < t->cap; i++) {
            const slot_t *sl = &t->slots[i];
            uint32_t start, size;
            if (!sl->n)
                continue;
            // The leaf by its function's start, or its own address with bit 0 set where no name covers it.
            uint32_t leaf = elf_function_at(s, sl->pc, &start, &size) ? start : sl->pc | 1u;
            ok &= count(&lines, STACKS_MAX, leaf, sl->chain, sl->n);
        }
        for (uint32_t i = 0; i < lines.cap; i++) {
            const slot_t *sl = &lines.slots[i];
            if (!sl->n)
                continue;
            fprintf(f, "core%d", core);
            if (sl->chain != NO_CHAIN) {
                const chain_t *c = &P.chains[sl->chain];
                for (uint32_t j = c->len; j-- > 0;)
                    frame_name(f, caller_addr(P.words[c->at + j]));
            }
            frame_name(f, sl->pc & ~1u);
            fprintf(f, " %llu\n", (unsigned long long)sl->n);
        }
        free(lines.slots);
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Commands

static bool fail(char *out, size_t len, const char *fmt, const char *arg)
{
    snprintf(out, len, fmt, arg);
    return false;
}

static void start(bool calls, uint64_t us, char *out, size_t len)
{
    bool had = samples(0) || samples(1), differs = calls != P.calls || us * PS_PER_US != P.period;
    // Samples taken another way cannot be added to these.
    if (had && differs)
        clear();
    P.calls = calls;
    P.period = us * PS_PER_US;
    chip_t *m = debug_chip();
    for (int i = 0; i < 2; i++)
        P.next[i] = (m ? m->core[i].t : 0) + gap();
    profile_on = true;
    snprintf(out, len, "Sampling every %llu us of emulated time%s%s.", (unsigned long long)us,
             calls ? ", with callers" : "", had && differs ? "; the samples taken before were cleared" : "");
}

bool profile_command(int n, char **word, const char *file, char *out, size_t len)
{
    const char *c = n ? word[0] : "";
    out[0] = 0;
    if (!strcmp(c, "start")) {
        bool calls = false;
        uint64_t us = DEFAULT_US;
        for (int i = 1; i < n; i++) {
            char *end = NULL;
            if (!strcmp(word[i], "calls")) {
                calls = true;
            } else if (!strcmp(word[i], "every") && i + 1 < n) {
                us = strtoull(word[++i], &end, 10);
                if (*end || us < 1 || us > 1000000)
                    return fail(out, len, "\"%s\" is not a time between samples, in microseconds from 1 to 1000000.",
                                word[i]);
            } else {
                return fail(out, len, "profile start takes calls and every <microseconds>, not \"%s\".", word[i]);
            }
        }
        start(calls, us, out, len);
    } else if (!strcmp(c, "stop") && n == 1) {
        snprintf(out, len, profile_on ? "Sampling stopped." : "No samples were being taken.");
        profile_on = false;
    } else if (!strcmp(c, "clear") && n == 1) {
        clear();
        snprintf(out, len, "The samples were cleared.");
    } else if ((!strcmp(c, "write") || !strcmp(c, "folded")) && n >= 2) {
        if (c[0] == 'f' && !P.calls)
            return fail(out, len, "%s", "The samples have no callers: take them with profile start calls.");
        if (!samples(0) && !samples(1))
            return fail(out, len, "%s", "No samples have been taken.");
        FILE *f = fopen(file, "w");
        if (!f)
            return fail(out, len, "Cannot write %s.", file);
        bool ok = true;
        if (c[0] == 'f')
            ok = folded(f);
        else
            report(&(sink_t){.f = f}, 0, true);
        ok &= !ferror(f);
        ok &= !fclose(f);
        if (!ok)
            return fail(out, len, "Could not write all of %s.", file);
        snprintf(out, len, "Wrote the %s to %s.", c[0] == 'f' ? "samples with their callers" : "profile", file);
    } else if (n <= 1) {
        char *end = NULL;
        unsigned long top = n ? strtoul(c, &end, 10) : 20;
        if (n && (*end || !top))
            return fail(out, len, "There is no profile command \"%s\".", c);
        report(&(sink_t){.out = out, .len = len}, (uint32_t)top, false);
    } else {
        return fail(out, len, "profile %s does not take that.", c);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// For a frontend

void picocalc_sim_dbg_profile(picocalc_sim_dbg_profile_t *p)
{
    picocalc_sim_machine_lock();
    *p = (picocalc_sim_dbg_profile_t){.on = profile_on,
                                      .calls = P.calls,
                                      .every_us = (uint32_t)(P.period / PS_PER_US),
                                      .lost = P.lost};
    for (int i = 0; i < 2; i++) {
        p->ran[i] = P.ran[i];
        p->asleep[i] = P.asleep[i];
        p->stopped[i] = P.stopped[i];
    }
    picocalc_sim_machine_unlock();
}

int picocalc_sim_dbg_profile_rows(picocalc_sim_dbg_profile_row_t *out, int max)
{
    picocalc_sim_machine_lock();
    fns_t F;
    int n = 0;
    if (gather(&F)) {
        order_core = -1;
        qsort(F.fn, F.n, sizeof(*F.fn), by_self);
        for (uint32_t i = 0; i < F.n && n < max; i++, n++) {
            const fn_t *f = &F.fn[i];
            out[n] = (picocalc_sim_dbg_profile_row_t){.addr = f->addr, .size = f->size, .hot = f->hot, .named = f->name};
            fn_name(f, out[n].name, sizeof(out[n].name));
            memcpy(out[n].self, f->self, sizeof(out[n].self));
            memcpy(out[n].total, f->total, sizeof(out[n].total));
        }
    }
    fns_free(&F);
    picocalc_sim_machine_unlock();
    return n;
}

void picocalc_sim_dbg_profile_at(int core, const uint32_t *addrs, int n, uint64_t *out)
{
    picocalc_sim_machine_lock();
    const table_t *t = &P.places[core == 1];
    for (int i = 0; i < n; i++)
        out[i] = t->cap ? slot_of((table_t *)t, addrs[i], 0)->n : 0;
    picocalc_sim_machine_unlock();
}
