#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chip.h"
#include "debug.h"
#include "elf.h"
#include "expr.h"
#include "history.h"
#include "profile.h"
#include "picocalc-sim/debugger.h"
#include "picocalc-sim/sim.h"

// The stops that emu/debug.h describes. They are changed and read only with the machine's lock
// held, and they outlive the chip, as breakpoints do, so that a restart keeps them.

#define MAX_STOPS 64
#define HIT_LOG 2048
#define MSG_VALUES 4
#define MAX_WORDS 64
// How far below a stack's lowest address an sp can be and still be taken as that stack's, rather
// than as another stack the firmware has moved the core to.
#define STACK_REACH 0x10000u
// The addresses a null pointer stop covers, and the boot ROM's header in them, which firmware
// reads to find the ROM's functions.
#define NULL_SPAN 0x1000u
#define ROM_HEADER 0x10u
#define ROM_HEADER_END 0x20u

enum { ACC_WRITE = 1, ACC_READ = 2 };
enum { IF_ANY, IF_CHANGES, IF_EQUALS };

typedef struct {
    int id, kind, client;
    unsigned access, cond;
    bool log, enabled, once;
    // A stop set to act once has, and goes at the next tidy.
    bool spent;
    // The core it applies to, or -1 for either; how many hits go by before it acts.
    int core;
    uint32_t after;
    // A watch's range and the value it waits for; an SD stop's first and last block; a code
    // breakpoint's address. len_given is a watch's length given in the command rather than taken
    // from what it watches.
    uint32_t addr, len, value;
    bool len_given;
    // A stack stop's lowest address for each core's main stack, 0 for a core it leaves alone; the
    // lowest sp each core has been seen at below it, 0 if never; and whether each core's sp is
    // below it now, as far as the last look found.
    uint32_t limit[2], low[2];
    bool below[2];
    // A network stop's host, as a dotted address or a name, and port; empty and 0 for any.
    char host[64];
    uint16_t port;
    // The address as it was given, for the list.
    char expr[64];
    uint32_t hits;
    // A code breakpoint's condition and log message as given, and compiled. In msg each value the
    // message shows is a \1 followed by its format letter.
    char if_text[128], message[128];
    bool has_if;
    expr_t if_expr;
    char msg[160];
    int nvalues;
    expr_t values[MSG_VALUES];
} stop_t;

static stop_t stops[MAX_STOPS];
static int nstops, next_id = 1;
static bool spent_any;
static picocalc_sim_dbg_hit_t hit_log[HIT_LOG];
static uint64_t hit_seq, hits_cleared;
static char reason[256];
static bool gdb_watch_hit;
static uint32_t gdb_watch_addr;
static int gdb_watch_access;

static bool fail(char *out, size_t len, const char *fmt, const char *arg)
{
    snprintf(out, len, fmt, arg);
    return false;
}

// " (name)" or " (name+0x12)" for an address in a function or variable, otherwise "".
static const char *note(uint32_t addr, char *buf, size_t len)
{
    uint32_t off;
    const char *name = elf_symbol_at(debug_symbols(), addr, &off);
    if (!name)
        buf[0] = 0;
    else if (off)
        snprintf(buf, len, " (%s+0x%x)", name, (unsigned)off);
    else
        snprintf(buf, len, " (%s)", name);
    return buf;
}

static bool active(const stop_t *s)
{
    return s->enabled && !s->spent;
}

// The machine's breakpoints for code stops are those of every code stop that is on.
static void sync_code(void)
{
    uint32_t have[DEBUG_MAX_BREAKPOINTS];
    int n = debug_breakpoints(DEBUG_STOPS, have, DEBUG_MAX_BREAKPOINTS);
    for (int i = 0; i < n && i < DEBUG_MAX_BREAKPOINTS; i++) {
        bool wanted = false;
        for (int k = 0; k < nstops && !wanted; k++)
            wanted = stops[k].kind == PICOCALC_SIM_STOP_CODE && active(&stops[k]) && stops[k].addr == have[i];
        if (!wanted)
            debug_breakpoint(DEBUG_STOPS, have[i], false);
    }
    for (int k = 0; k < nstops; k++)
        if (stops[k].kind == PICOCALC_SIM_STOP_CODE && active(&stops[k]))
            debug_breakpoint(DEBUG_STOPS, stops[k].addr, true);
}

// The pages a watch covers go back into the tables, or come out, and translated code goes too, as
// it may read a literal from SRAM straight from the page it was built against.
static void changed(void)
{
    sync_code();
    chip_t *m = debug_chip();
    if (!m)
        return;
    chip_rebuild_pages(m);
    cpu_code_changed(m);
}

// Each core is told of an sp below the highest of its stack stops' lowest addresses, and while a
// stop has seen it below, of every sp, so that the stop learns when the stack has come back.
static void stack_floors(chip_t *m)
{
    uint32_t floors[2] = {0, 0};
    for (int i = 0; i < nstops; i++) {
        const stop_t *s = &stops[i];
        for (int core = 0; core < 2 && s->kind == PICOCALC_SIM_STOP_STACK && active(s); core++) {
            uint32_t floor = s->below[core] ? UINT32_MAX : s->limit[core];
            if (floor > floors[core])
                floors[core] = floor;
        }
    }
    for (int core = 0; core < 2; core++)
        cpu_stack_stop(&m->core[core], floors[core]);
}

void debug_stops_pages(chip_t *m)
{
    m->watching = m->fault_stop = false;
    stack_floors(m);
    for (int i = 0; i < nstops; i++) {
        const stop_t *s = &stops[i];
        if (!active(s))
            continue;
        if (s->kind == PICOCALC_SIM_STOP_FAULT)
            m->fault_stop = true;
        if (s->kind == PICOCALC_SIM_STOP_NULL) {
            m->watching = true;
            m->rpage[0] = m->rpage_plain[0] = NULL;
        }
        if (s->kind != PICOCALC_SIM_STOP_WATCH)
            continue;
        m->watching = true;
        uint64_t last = ((uint64_t)s->addr + s->len - 1) >> 16;
        for (uint64_t p = s->addr >> 16; p <= last && p < 0x10000; p++) {
            if (s->access & ACC_WRITE)
                m->wpage[p] = NULL;
            if (s->access & ACC_READ)
                m->rpage[p] = m->rpage_plain[p] = NULL;
        }
    }
}

static void record(const chip_t *m, const char *text, const uint32_t *pc, const uint32_t *addr)
{
    picocalc_sim_dbg_hit_t *h = &hit_log[hit_seq % HIT_LOG];
    memset(h, 0, sizeof(*h));
    h->seq = ++hit_seq;
    h->us = m ? m->now / PS_PER_US : 0;
    if (pc) {
        h->has_pc = true;
        h->pc = *pc;
    }
    if (addr) {
        h->has_addr = true;
        h->addr = *addr;
    }
    snprintf(h->text, sizeof(h->text), "%s", text);
}

// Whether a stop applies to what core c (NULL for DMA or a device) did, before its own test.
static bool applies(const stop_t *s, const cpu_t *c)
{
    return active(s) && (s->core < 0 || (c && c->id == s->core));
}

// Counts a hit of a stop whose test passed, and says whether it acts on it: not while its first
// `after` hits go by, and only once if it was set to.
static bool counts(stop_t *s)
{
    s->hits++;
    if (s->hits <= s->after)
        return false;
    if (s->once) {
        s->spent = true;
        spent_any = true;
    }
    return true;
}

// Logs what happened, then halts the machine if any stop that acted is set to. A core's own access
// stops that core after the instruction making it, as a hardware watchpoint does; anything else
// stops the machine at the end of the slice running.
static void fire(chip_t *m, cpu_t *c, const char *text, bool halt, const stop_t *gdb_watch, const uint32_t *pc,
                 const uint32_t *addr)
{
    record(m, text, pc, addr);
    if (!halt)
        return;
    if (!reason[0]) {
        snprintf(reason, sizeof(reason), "%s", text);
        if (gdb_watch) {
            gdb_watch_hit = true;
            gdb_watch_addr = gdb_watch->addr;
            gdb_watch_access = (int)gdb_watch->access;
        }
    }
    if (c && c->state == CPU_RUN) {
        c->state = CPU_HALT;
        c->check_exc = true;
    } else {
        atomic_store(&m->dbg->stop_req, true);
    }
}

// The value a watch of up to 4 bytes covers once the access is done.
static bool watched_value(chip_t *m, cpu_t *c, const stop_t *s, uint32_t addr, int size, uint32_t v, bool write,
                          uint32_t *out)
{
    if (s->len > 4)
        return false;
    uint32_t value = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t a = s->addr + i, byte;
        if (write && a >= addr && a < addr + (uint32_t)size) {
            byte = (v >> (8 * (a - addr))) & 0xff;
        } else {
            bool ok;
            byte = expr_peek(c ? c : &m->core[0], a, 1, &ok);
            if (!ok)
                return false;
        }
        value |= byte << (8 * i);
    }
    *out = value;
    return true;
}

void debug_stack_low(cpu_t *c, bool entry)
{
    // The stops are for each core's main stack, which a thread on the process stack is not using.
    if (!c->ipsr && (cpu_debug_read(c, CPU_DREG_CONTROL) & 2))
        return;
    uint32_t sp = c->r[13];
    bool turned = false;
    for (int i = 0; i < nstops; i++) {
        stop_t *s = &stops[i];
        uint32_t limit = s->kind == PICOCALC_SIM_STOP_STACK ? s->limit[c->id] : 0;
        if (!limit || !applies(s, c))
            continue;
        bool below = sp < limit && limit - sp <= STACK_REACH;
        if (below && (!s->low[c->id] || sp < s->low[c->id]))
            s->low[c->id] = sp;
        if (below == s->below[c->id])
            continue;
        s->below[c->id] = below;
        turned = true;
        if (!below || !counts(s))
            continue;
        char by[128], fn[96], text[240];
        if (entry)
            snprintf(by, sizeof(by), "as exception %u was taken", (unsigned)c->ipsr);
        else
            snprintf(by, sizeof(by), "by %08x%s", (unsigned)c->cur_pc, note(c->cur_pc, fn, sizeof(fn)));
        snprintf(text, sizeof(text), "core %d's stack overflowed: sp went to %08x, %u byte%s below its lowest address "
                 "%08x, %s", c->id, (unsigned)sp, (unsigned)(limit - sp), limit - sp == 1 ? "" : "s", (unsigned)limit, by);
        fire(c->m, c, text, !s->log, NULL, entry ? NULL : &c->cur_pc, &sp);
    }
    if (turned)
        stack_floors(c->m);
}

// An access in the first NULL_SPAN bytes by anything but the boot ROM's own code, other than a
// read of the ROM's header.
static void null_access(chip_t *m, cpu_t *c, stop_t *s, uint32_t addr, int size, uint32_t v, bool write)
{
    if (addr >= NULL_SPAN || !applies(s, c) || (c && c->cur_pc < (m->rp2040 ? 0x4000u : ROM_SIZE)))
        return;
    if (!write && addr >= ROM_HEADER && addr + (uint32_t)size <= ROM_HEADER_END)
        return;
    if (!counts(s))
        return;
    char who[24], by[128] = "", text[240];
    if (c) {
        char fn[96];
        snprintf(who, sizeof(who), "core %d", c->id);
        snprintf(by, sizeof(by), ", by %08x%s", (unsigned)c->cur_pc, note(c->cur_pc, fn, sizeof(fn)));
    } else {
        snprintf(who, sizeof(who), "DMA channel %d", m->dma_ch);
    }
    snprintf(text, sizeof(text), "%s %s %d byte%s at %08x through a null pointer: %0*x%s", who, write ? "wrote" : "read",
             size, size > 1 ? "s" : "", (unsigned)addr, size * 2, (unsigned)v, by);
    fire(m, c, text, !s->log, NULL, c ? &c->cur_pc : NULL, &addr);
}

void debug_watch_access(chip_t *m, cpu_t *c, uint32_t addr, int size, uint32_t v, bool write)
{
    bool matched = false, halt = false, old_ok = false, old_read = false;
    uint32_t old = 0;
    const stop_t *gdb_watch = NULL;
    for (int i = 0; i < nstops; i++) {
        stop_t *s = &stops[i];
        if (s->kind == PICOCALC_SIM_STOP_NULL)
            null_access(m, c, s, addr, size, v, write);
        if (s->kind != PICOCALC_SIM_STOP_WATCH || !(s->access & (write ? ACC_WRITE : ACC_READ)) || !applies(s, c))
            continue;
        if ((uint64_t)addr + (uint64_t)size <= s->addr || (uint64_t)addr >= (uint64_t)s->addr + s->len)
            continue;
        if (write && !old_read) {
            old = expr_peek(c ? c : &m->core[0], addr, size, &old_ok);
            old_read = true;
        }
        if (s->cond == IF_CHANGES && write && old_ok && old == v)
            continue;
        uint32_t now;
        if (s->cond == IF_EQUALS && (!watched_value(m, c, s, addr, size, v, write, &now) || now != s->value))
            continue;
        if (!counts(s))
            continue;
        matched = true;
        if (!s->log) {
            halt = true;
            if (s->client == DEBUG_GDB && !gdb_watch)
                gdb_watch = s;
        }
    }
    if (!matched)
        return;
    char who[24], at[96], by[128], from[24], text[200];
    if (c)
        snprintf(who, sizeof(who), "core %d", c->id);
    else
        snprintf(who, sizeof(who), "DMA channel %d", m->dma_ch);
    by[0] = 0;
    if (c) {
        char fn[96];
        snprintf(by, sizeof(by), ", by %08x%s", (unsigned)c->cur_pc, note(c->cur_pc, fn, sizeof(fn)));
    }
    note(addr, at, sizeof(at));
    if (write) {
        if (old_ok)
            snprintf(from, sizeof(from), "%0*x -> ", size * 2, (unsigned)old);
        else
            snprintf(from, sizeof(from), "? -> ");
        snprintf(text, sizeof(text), "%s wrote %d byte%s at %08x%s: %s%0*x%s", who, size, size > 1 ? "s" : "",
                 (unsigned)addr, at, from, size * 2, (unsigned)v, by);
    } else {
        snprintf(text, sizeof(text), "%s read %d byte%s at %08x%s: %0*x%s", who, size, size > 1 ? "s" : "",
                 (unsigned)addr, at, size * 2, (unsigned)v, by);
    }
    fire(m, c, text, halt, gdb_watch, c ? &c->cur_pc : NULL, &addr);
}

void debug_breakpoint_hit(cpu_t *c, uint32_t pc)
{
    char fn[96], text[200];
    snprintf(text, sizeof(text), "core %d reached a breakpoint at %08x%s", c->id, (unsigned)pc,
             note(pc, fn, sizeof(fn)));
    record(c->m, text, &pc, NULL);
}

// A string in memory for a message: printable characters as they are and the rest escaped.
static void format_message(const stop_t *s, cpu_t *c, char *out, size_t len)
{
    size_t at = 0;
    int k = 0;
    for (const char *p = s->msg; *p && at + 1 < len; p++) {
        if (*p != '\1') {
            out[at++] = *p;
            continue;
        }
        char fmt = *++p, buf[160];
        uint32_t v;
        if (!expr_eval(&s->values[k++], c, &v))
            snprintf(buf, sizeof(buf), "?");
        else
            expr_format(c, v, fmt, buf, sizeof(buf));
        for (const char *b = buf; *b && at + 1 < len; b++)
            out[at++] = *b;
    }
    out[at] = 0;
}

bool debug_code_stop(cpu_t *c, uint32_t pc)
{
    bool halt = false;
    for (int i = 0; i < nstops; i++) {
        stop_t *s = &stops[i];
        if (s->kind != PICOCALC_SIM_STOP_CODE || s->addr != pc || !applies(s, c))
            continue;
        uint32_t v;
        if (s->has_if && (!expr_eval(&s->if_expr, c, &v) || !v))
            continue;
        if (!counts(s))
            continue;
        char fn[96], text[200];
        note(pc, fn, sizeof(fn));
        if (s->log && s->msg[0]) {
            char message[160];
            format_message(s, c, message, sizeof(message));
            snprintf(text, sizeof(text), "core %d at %08x%.60s: %.100s", c->id, (unsigned)pc, fn, message);
        } else {
            snprintf(text, sizeof(text), "core %d reached a breakpoint at %08x%s", c->id, (unsigned)pc, fn);
        }
        record(c->m, text, &pc, NULL);
        halt |= !s->log;
    }
    return halt;
}

static const char *exception_name(unsigned exc)
{
    switch (exc) {
    case 2: return "NMI";
    case 3: return "HardFault";
    case 4: return "MemManage fault";
    case 5: return "BusFault";
    case 6: return "UsageFault";
    case 7: return "SecureFault";
    default: return "exception";
    }
}

void debug_fault_taken(cpu_t *c, unsigned exc, unsigned from, uint32_t pc, const char *why, bool lockup)
{
    bool matched = false, halt = false;
    for (int i = 0; i < nstops; i++) {
        stop_t *s = &stops[i];
        if (s->kind == PICOCALC_SIM_STOP_FAULT && applies(s, c) && counts(s)) {
            matched = true;
            halt |= !s->log;
        }
    }
    if (!matched)
        return;
    char fn[96], text[200];
    note(pc, fn, sizeof(fn));
    if (lockup)
        snprintf(text, sizeof(text), "core %d locked up: %s at %08x%s", c->id, why, (unsigned)pc, fn);
    else if (from != exc)
        snprintf(text, sizeof(text), "core %d %s, escalated from %s: %s at %08x%s", c->id, exception_name(exc),
                 exception_name(from), why, (unsigned)pc, fn);
    else
        snprintf(text, sizeof(text), "core %d %s: %s at %08x%s", c->id, exception_name(exc), why, (unsigned)pc, fn);
    // A locked-up core cannot halt where it stands, so the machine stops around it.
    fire(c->m, lockup ? NULL : c, text, halt, NULL, &pc, NULL);
}

void picocalc_sim_dbg_sd_block(bool write, uint32_t block)
{
    picocalc_sim_machine_lock();
    int kind = write ? PICOCALC_SIM_STOP_SD_WRITE : PICOCALC_SIM_STOP_SD_READ;
    bool matched = false, halt = false;
    for (int i = 0; i < nstops; i++) {
        stop_t *s = &stops[i];
        if (s->kind == kind && applies(s, NULL) && block >= s->addr && block <= s->len && counts(s)) {
            matched = true;
            halt |= !s->log;
        }
    }
    chip_t *m = debug_chip();
    if (matched && m) {
        char text[64];
        snprintf(text, sizeof(text), "SD card: %s block %u", write ? "wrote" : "read", (unsigned)block);
        fire(m, NULL, text, halt, NULL, NULL, NULL);
    }
    picocalc_sim_machine_unlock();
}

static bool parse_ip(const char *s, uint32_t *ip)
{
    unsigned a, b, c, d;
    char end;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &end) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
        return false;
    *ip = a << 24 | b << 16 | c << 8 | d;
    return true;
}

// A name matches itself and any name ending in "." and it, as example.com matches www.example.com.
static bool host_matches(const char *want, uint32_t ip, const char *name)
{
    uint32_t want_ip;
    if (!want[0])
        return true;
    if (parse_ip(want, &want_ip))
        return want_ip == ip;
    if (!name)
        return false;
    size_t n = strlen(name), w = strlen(want);
    if (n == w)
        return !strcasecmp(name, want);
    return n > w && name[n - w - 1] == '.' && !strcasecmp(name + n - w, want);
}

void picocalc_sim_dbg_net_connect(uint32_t ip, uint16_t port, const char *name)
{
    picocalc_sim_machine_lock();
    bool matched = false, halt = false;
    for (int i = 0; i < nstops; i++) {
        stop_t *s = &stops[i];
        if (s->kind == PICOCALC_SIM_STOP_NET_CONNECT && applies(s, NULL) && (!s->port || s->port == port) &&
            host_matches(s->host, ip, name) && counts(s)) {
            matched = true;
            halt |= !s->log;
        }
    }
    chip_t *m = debug_chip();
    if (matched && m) {
        char text[200];
        snprintf(text, sizeof(text), "TCP connect to %u.%u.%u.%u:%u%s%s%s", (unsigned)(ip >> 24),
                 (unsigned)(ip >> 16) & 255, (unsigned)(ip >> 8) & 255, (unsigned)ip & 255, (unsigned)port,
                 name ? " (" : "", name ? name : "", name ? ")" : "");
        fire(m, NULL, text, halt, NULL, NULL, NULL);
    }
    picocalc_sim_machine_unlock();
}

// ---------------------------------------------------------------------------------------------
// The list

#define NO_ROOM "No room for another breakpoint: the machine takes breakpoints at 64 addresses."

static bool add(const stop_t *s, char *out, size_t len)
{
    if (nstops == MAX_STOPS)
        return fail(out, len, "%s", "No room for another stop.");
    if (s->kind == PICOCALC_SIM_STOP_CODE && s->enabled && !debug_breakpoint(DEBUG_STOPS, s->addr, true))
        return fail(out, len, "%s", NO_ROOM);
    debug_attach(s->client, true);
    stops[nstops] = *s;
    stops[nstops].id = next_id++;
    nstops++;
    changed();
    return true;
}

// Keeps the rest in the order they were added, as the lists show them.
static void remove_at(int i)
{
    memmove(&stops[i], &stops[i + 1], (size_t)(nstops - i - 1) * sizeof(stops[0]));
    nstops--;
}

void debug_stops_tidy(void)
{
    if (!spent_any)
        return;
    spent_any = false;
    for (int i = 0; i < nstops;)
        if (stops[i].spent)
            remove_at(i);
        else
            i++;
    changed();
}

static void command_of(const stop_t *s, char *out, size_t len);

// How far below its lowest address a stack stop has seen each core's sp, to follow what it is.
static const char *depths(const stop_t *s, char *out, size_t len)
{
    size_t at = 0;
    out[0] = 0;
    for (int core = 0; core < 2 && at < len; core++)
        if (s->low[core])
            at += (size_t)snprintf(out + at, len - at, ", core %d has been %u bytes below", core,
                                   (unsigned)(s->limit[core] - s->low[core]));
    return out;
}

static void describe(const stop_t *s, picocalc_sim_dbg_stop_t *d)
{
    memset(d, 0, sizeof(*d));
    d->id = s->id;
    d->kind = s->kind;
    d->addr = s->addr;
    d->log = s->log;
    d->enabled = s->enabled;
    d->core = s->core;
    d->hits = s->hits;
    snprintf(d->cond, sizeof(d->cond), "%s", s->if_text);
    snprintf(d->message, sizeof(d->message), "%s", s->message);
    command_of(s, d->command, sizeof(d->command));
    switch (s->kind) {
    case PICOCALC_SIM_STOP_CODE: {
        uint32_t off;
        const char *name = elf_symbol_at(debug_symbols(), s->addr, &off);
        if (name && off)
            snprintf(d->what, sizeof(d->what), "%.80s+0x%x (%08x)", name, (unsigned)off, (unsigned)s->addr);
        else if (name)
            snprintf(d->what, sizeof(d->what), "%.80s (%08x)", name, (unsigned)s->addr);
        else
            snprintf(d->what, sizeof(d->what), "%08x", (unsigned)s->addr);
        if (s->has_if)
            snprintf(d->when, sizeof(d->when), "executed if %s", s->if_text);
        else
            snprintf(d->when, sizeof(d->when), "executed");
        break;
    }
    case PICOCALC_SIM_STOP_WATCH: {
        char hex[12];
        snprintf(hex, sizeof(hex), "%08x", (unsigned)s->addr);
        if (strcasecmp(s->expr, hex))
            snprintf(d->what, sizeof(d->what), "%s (%08x), %u byte%s", s->expr, (unsigned)s->addr, (unsigned)s->len,
                     s->len > 1 ? "s" : "");
        else
            snprintf(d->what, sizeof(d->what), "%08x, %u byte%s", (unsigned)s->addr, (unsigned)s->len,
                     s->len > 1 ? "s" : "");
        const char *acc = s->access == ACC_WRITE ? "write" : s->access == ACC_READ ? "read" : "read or write";
        if (s->cond == IF_CHANGES)
            snprintf(d->when, sizeof(d->when), "%s, value changes", acc);
        else if (s->cond == IF_EQUALS)
            snprintf(d->when, sizeof(d->when), "%s, value = 0x%x", acc, (unsigned)s->value);
        else
            snprintf(d->when, sizeof(d->when), "%s", acc);
        break;
    }
    case PICOCALC_SIM_STOP_SD_WRITE:
    case PICOCALC_SIM_STOP_SD_READ:
        if (s->addr == 0 && s->len == UINT32_MAX)
            snprintf(d->what, sizeof(d->what), "any block");
        else if (s->addr == s->len)
            snprintf(d->what, sizeof(d->what), "block %u", (unsigned)s->addr);
        else if (s->len == UINT32_MAX)
            snprintf(d->what, sizeof(d->what), "blocks from %u", (unsigned)s->addr);
        else
            snprintf(d->what, sizeof(d->what), "blocks %u to %u", (unsigned)s->addr, (unsigned)s->len);
        snprintf(d->when, sizeof(d->when), "SD card %s", s->kind == PICOCALC_SIM_STOP_SD_WRITE ? "write" : "read");
        break;
    case PICOCALC_SIM_STOP_NET_CONNECT:
        if (s->port)
            snprintf(d->what, sizeof(d->what), "%s, port %u", s->host[0] ? s->host : "any host", (unsigned)s->port);
        else
            snprintf(d->what, sizeof(d->what), "%s, any port", s->host[0] ? s->host : "any host");
        snprintf(d->when, sizeof(d->when), "TCP connect");
        break;
    case PICOCALC_SIM_STOP_FAULT:
        if (s->core < 0)
            snprintf(d->what, sizeof(d->what), "any core");
        else
            snprintf(d->what, sizeof(d->what), "core %d", s->core);
        snprintf(d->when, sizeof(d->when), "fault taken");
        break;
    case PICOCALC_SIM_STOP_STACK: {
        const elf_symbols_t *syms = debug_symbols();
        static const char *const names[] = {" (__StackBottom)", " (__StackOneBottom)"};
        size_t at = 0;
        for (int core = 0; core < 2 && at < sizeof(d->what); core++)
            if (s->limit[core])
                at += (size_t)snprintf(d->what + at, sizeof(d->what) - at, "%score %d below %08x%s", at ? ", " : "", core,
                                       (unsigned)s->limit[core],
                                       syms->stack_bottom[core] == s->limit[core] ? names[core] : "");
        char deep[96];
        snprintf(d->when, sizeof(d->when), "stack overflows%s", depths(s, deep, sizeof(deep)));
        d->addr = s->limit[0] ? s->limit[0] : s->limit[1];
        break;
    }
    case PICOCALC_SIM_STOP_NULL:
        if (s->core < 0)
            snprintf(d->what, sizeof(d->what), "any core or DMA");
        else
            snprintf(d->what, sizeof(d->what), "core %d", s->core);
        snprintf(d->when, sizeof(d->when), "null pointer read or written");
        break;
    }
    size_t at = strlen(d->when);
    if (s->after)
        at += (size_t)snprintf(d->when + at, sizeof(d->when) - at, ", after %u hit%s", (unsigned)s->after,
                               s->after == 1 ? "" : "s");
    if (s->once && at < sizeof(d->when))
        snprintf(d->when + at, sizeof(d->when) - at, ", once");
}

static const char *kind_word(int kind)
{
    switch (kind) {
    case PICOCALC_SIM_STOP_CODE: return "break";
    case PICOCALC_SIM_STOP_WATCH: return "watch";
    case PICOCALC_SIM_STOP_SD_WRITE: return "sd-write";
    case PICOCALC_SIM_STOP_SD_READ: return "sd-read";
    case PICOCALC_SIM_STOP_NET_CONNECT: return "net-connect";
    case PICOCALC_SIM_STOP_FAULT: return "fault";
    case PICOCALC_SIM_STOP_STACK: return "stack-overflow";
    case PICOCALC_SIM_STOP_NULL: return "null-pointer";
    default: return "?";
    }
}

// The kinds the on and off commands take.
static int event_kind(const char *word)
{
    for (int k = PICOCALC_SIM_STOP_SD_WRITE; k <= PICOCALC_SIM_STOP_NULL; k++)
        if (!strcmp(word, kind_word(k)))
            return k;
    return -1;
}

// The command that sets the stop again, with names looked up afresh.
static void command_of(const stop_t *s, char *out, size_t len)
{
    int at;
    switch (s->kind) {
    case PICOCALC_SIM_STOP_CODE:
        at = snprintf(out, len, "break %s%s%s", s->expr, s->has_if ? " if " : "", s->if_text);
        break;
    case PICOCALC_SIM_STOP_WATCH: {
        static const char *const access[] = {"", "write", "read", "access"};
        char size[16] = "", cond[24] = "";
        if (s->len_given)
            snprintf(size, sizeof(size), " %u", (unsigned)s->len);
        if (s->cond == IF_CHANGES)
            snprintf(cond, sizeof(cond), " changes");
        else if (s->cond == IF_EQUALS)
            snprintf(cond, sizeof(cond), " =0x%x", (unsigned)s->value);
        at = snprintf(out, len, "watch %s%s %s%s", s->expr, size, access[s->access & 3], cond);
        break;
    }
    case PICOCALC_SIM_STOP_SD_WRITE:
    case PICOCALC_SIM_STOP_SD_READ:
        if (s->addr == 0 && s->len == UINT32_MAX)
            at = snprintf(out, len, "on %s", kind_word(s->kind));
        else if (s->len == UINT32_MAX)
            at = snprintf(out, len, "on %s %u", kind_word(s->kind), (unsigned)s->addr);
        else
            at = snprintf(out, len, "on %s %u %u", kind_word(s->kind), (unsigned)s->addr, (unsigned)s->len);
        break;
    case PICOCALC_SIM_STOP_NET_CONNECT: {
        char port[8] = "";
        if (s->port)
            snprintf(port, sizeof(port), ":%u", (unsigned)s->port);
        at = snprintf(out, len, "on net-connect%s%s%s", s->host[0] || s->port ? " " : "", s->host, port);
        break;
    }
    case PICOCALC_SIM_STOP_STACK:
        at = snprintf(out, len, "on stack-overflow%s%s", s->expr[0] ? " " : "", s->expr);
        break;
    case PICOCALC_SIM_STOP_NULL:
        at = snprintf(out, len, "on null-pointer");
        break;
    default:
        at = snprintf(out, len, "on fault");
        break;
    }
    if (at < 0 || (size_t)at >= len)
        return;
    if (s->core >= 0)
        at += snprintf(out + at, len - (size_t)at, " core %d", s->core);
    if (s->after && (size_t)at < len)
        at += snprintf(out + at, len - (size_t)at, " after %u", (unsigned)s->after);
    if (s->once && (size_t)at < len)
        at += snprintf(out + at, len - (size_t)at, " once");
    if (!s->enabled && (size_t)at < len)
        at += snprintf(out + at, len - (size_t)at, " disabled");
    // A message runs to the end of the line, and its quotes keep any it starts and ends with.
    if (s->log && (size_t)at < len)
        snprintf(out + at, len - (size_t)at, s->message[0] ? " log \"%s\"" : " log", s->message);
}

// A stop as the text commands show it. A watch's "when" carries its hit options already.
static void sentence(const stop_t *s, char *out, size_t len)
{
    picocalc_sim_dbg_stop_t d;
    describe(s, &d);
    char deep[96];
    int at;
    if (s->kind == PICOCALC_SIM_STOP_CODE)
        at = snprintf(out, len, "break %s%s%s", d.what, s->has_if ? " if " : "", s->if_text);
    else if (s->kind == PICOCALC_SIM_STOP_WATCH)
        at = snprintf(out, len, "watch %s, %s", d.what, d.when);
    else if (s->kind == PICOCALC_SIM_STOP_FAULT || s->kind == PICOCALC_SIM_STOP_NULL)
        at = snprintf(out, len, "%s on %s", kind_word(s->kind), d.what);
    else if (s->kind == PICOCALC_SIM_STOP_STACK)
        at = snprintf(out, len, "%s %s%s", kind_word(s->kind), d.what, depths(s, deep, sizeof(deep)));
    else
        at = snprintf(out, len, "%s %s", kind_word(s->kind), d.what);
    char more[96] = "";
    int m = 0;
    bool core_said = s->kind == PICOCALC_SIM_STOP_FAULT || s->kind == PICOCALC_SIM_STOP_STACK ||
                     s->kind == PICOCALC_SIM_STOP_NULL;
    if (s->core >= 0 && !core_said)
        m += snprintf(more + m, sizeof(more) - (size_t)m, ", core %d", s->core);
    if (s->kind != PICOCALC_SIM_STOP_WATCH && s->after)
        m += snprintf(more + m, sizeof(more) - (size_t)m, ", after %u hit%s", (unsigned)s->after,
                      s->after == 1 ? "" : "s");
    if (s->kind != PICOCALC_SIM_STOP_WATCH && s->once)
        m += snprintf(more + m, sizeof(more) - (size_t)m, ", once");
    if (!s->enabled)
        snprintf(more + m, sizeof(more) - (size_t)m, ", disabled");
    if (at < 0 || (size_t)at >= len)
        return;
    if (s->log && s->message[0])
        snprintf(out + at, len - (size_t)at, "%s; logs \"%s\"", more, s->message);
    else
        snprintf(out + at, len - (size_t)at, "%s; %s", more, s->log ? "logs" : "halts");
}

static void said(char *out, size_t len, const stop_t *s, const char *verb)
{
    char text[400];
    sentence(s, text, sizeof(text));
    snprintf(out, len, "%s %d: %s.", verb, s->id, text);
}

static bool number(const char *s, uint32_t *v)
{
    char *end;
    if (!isdigit((unsigned char)s[0]))
        return false;
    unsigned long x = strtoul(s, &end, 0);
    if (*end)
        return false;
    *v = (uint32_t)x;
    return true;
}

// A command line split into words, each with where it starts, for the conditions and messages
// that take the line's own text.
typedef struct {
    const char *line;
    char buf[512];
    char *tok[MAX_WORDS];
    int at[MAX_WORDS];
    int n;
} words_t;

static void split(words_t *w, const char *line)
{
    w->line = line;
    w->n = 0;
    snprintf(w->buf, sizeof(w->buf), "%s", line);
    for (char *p = w->buf; *p && w->n < MAX_WORDS;) {
        while (isspace((unsigned char)*p))
            *p++ = 0;
        if (!*p)
            break;
        w->at[w->n] = (int)(p - w->buf);
        w->tok[w->n++] = p;
        while (*p && !isspace((unsigned char)*p))
            p++;
    }
}

// The line's own text from word i to the end of word j - 1.
static void text_of(const words_t *w, int i, int j, char *out, size_t len)
{
    int end = w->at[j - 1] + (int)strlen(w->tok[j - 1]);
    snprintf(out, len, "%.*s", end - w->at[i], w->line + w->at[i]);
}

// The options every kind takes: returns 1 for one, 0 for a word that is not, and -1 for an error.
static int option(stop_t *s, const words_t *w, int *i, char *out, size_t len)
{
    const char *t = w->tok[*i];
    uint32_t v;
    if (!strcmp(t, "log")) {
        s->log = true;
    } else if (!strcmp(t, "halt")) {
        s->log = false;
    } else if (!strcmp(t, "once")) {
        s->once = true;
    } else if (!strcmp(t, "disabled")) {
        s->enabled = false;
    } else if (!strcmp(t, "core")) {
        if (*i + 1 >= w->n || !number(w->tok[*i + 1], &v) || v > 1)
            return fail(out, len, "%s", "core takes 0 or 1."), -1;
        if (s->kind == PICOCALC_SIM_STOP_SD_WRITE || s->kind == PICOCALC_SIM_STOP_SD_READ ||
            s->kind == PICOCALC_SIM_STOP_NET_CONNECT)
            return fail(out, len, "%s", "An SD card or network stop is not on a core."), -1;
        s->core = (int)v;
        ++*i;
    } else if (!strcmp(t, "after")) {
        if (*i + 1 >= w->n || !number(w->tok[*i + 1], &v))
            return fail(out, len, "%s", "after takes a number of hits."), -1;
        s->after = v;
        ++*i;
    } else {
        return 0;
    }
    return 1;
}

// Where an address the user gave points; the reason in out if nowhere.
static bool address(const char *text, uint32_t *addr, char *out, size_t len)
{
    char err[200];
    if (!picocalc_sim_dbg_eval(0, text, true, addr, err, sizeof(err)))
        return fail(out, len, "%s", err);
    return true;
}

// What watch and unwatch name: a variable's whole extent for its own name, the memory a place such
// as *p or byte(x) reads, or else the address the expression gives, with *len 0.
static bool watch_target(const char *text, uint32_t *addr, uint32_t *len, char *out, size_t outlen)
{
    uint32_t size;
    bool func;
    if (elf_symbol_find(debug_symbols(), text, addr, &size, &func) && !func) {
        *len = size;
        return true;
    }
    expr_t e;
    expr_place_t p;
    char err[200];
    chip_t *m = debug_chip();
    if (!expr_parse(text, true, &e, err, sizeof(err)))
        return fail(out, outlen, "%s", err);
    if (expr_place(&e, m ? &m->core[0] : NULL, &p) && !p.reg) {
        *addr = p.addr;
        *len = (uint32_t)p.size;
        return true;
    }
    *len = 0;
    return address(text, addr, out, outlen);
}

// A condition runs to the next of the options, of which core and after take a number.
static bool ends_condition(const words_t *w, int j)
{
    const char *t = w->tok[j];
    if (!strcmp(t, "log") || !strcmp(t, "halt") || !strcmp(t, "once") || !strcmp(t, "disabled"))
        return true;
    return (!strcmp(t, "core") || !strcmp(t, "after")) && j + 1 < w->n && isdigit((unsigned char)w->tok[j + 1][0]);
}

// The rest of the line from word i, without quotes around it.
static void message_of(const words_t *w, int i, char *out, size_t len)
{
    text_of(w, i, w->n, out, len);
    size_t n = strlen(out);
    if (n >= 2 && out[0] == '"' && out[n - 1] == '"') {
        memmove(out, out + 1, n - 2);
        out[n - 2] = 0;
    }
}

static bool compile_message(stop_t *s, char *out, size_t len)
{
    size_t at = 0;
    s->nvalues = 0;
    for (const char *p = s->message; *p;) {
        bool doubled = (p[0] == '{' && p[1] == '{') || (p[0] == '}' && p[1] == '}');
        if (doubled || *p != '{') {
            if (at + 1 < sizeof(s->msg))
                s->msg[at++] = *p;
            p += doubled ? 2 : 1;
            continue;
        }
        const char *end = strchr(p, '}');
        if (!end)
            return fail(out, len, "%s", "A { in the message has no } to close it.");
        char inner[128], fmt = 'u';
        snprintf(inner, sizeof(inner), "%.*s", (int)(end - p - 1), p + 1);
        char *colon = strrchr(inner, ':');
        if (colon) {
            if (strlen(colon + 1) != 1 || !strchr(EXPR_FORMATS, colon[1]))
                return fail(out, len, "\"%s\" is not a format: use u, d, x, c, s or f.", colon + 1);
            fmt = colon[1];
            *colon = 0;
        }
        if (s->nvalues == MSG_VALUES)
            return fail(out, len, "%s", "A message can show at most 4 values.");
        char err[200];
        if (!expr_parse(inner, false, &s->values[s->nvalues], err, sizeof(err)))
            return fail(out, len, "%s", err);
        s->nvalues++;
        if (at + 2 < sizeof(s->msg)) {
            s->msg[at++] = '\1';
            s->msg[at++] = fmt;
        }
        p = end + 1;
    }
    s->msg[at] = 0;
    return true;
}

static bool cmd_print(const words_t *w, char *out, size_t len)
{
    chip_t *m = debug_chip();
    if (!m)
        return fail(out, len, "%s", "No machine is running.");
    // Large for the stack, and only used with the lock held.
    static stop_t s;
    memset(&s, 0, sizeof(s));
    if (w->n > 1)
        message_of(w, 1, s.message, sizeof(s.message));
    if (!compile_message(&s, out, len))
        return false;
    format_message(&s, &m->core[0], out, len);
    return true;
}

static bool parse_break(int client, const words_t *w, stop_t *sp, char *out, size_t len)
{
    if (w->n < 2)
        return fail(out, len, "%s", "break needs an address or a function.");
    stop_t s = {.kind = PICOCALC_SIM_STOP_CODE, .client = client, .enabled = true, .core = -1};
    if (!address(w->tok[1], &s.addr, out, len))
        return false;
    s.addr &= ~1u;
    snprintf(s.expr, sizeof(s.expr), "%s", w->tok[1]);
    for (int i = 2; i < w->n; i++) {
        if (!strcmp(w->tok[i], "if")) {
            int j = i + 1;
            while (j < w->n && !ends_condition(w, j))
                j++;
            if (j == i + 1)
                return fail(out, len, "%s", "if needs a condition.");
            text_of(w, i + 1, j, s.if_text, sizeof(s.if_text));
            char err[200];
            if (!expr_parse(s.if_text, false, &s.if_expr, err, sizeof(err)))
                return fail(out, len, "%s", err);
            s.has_if = true;
            i = j - 1;
        } else if (!strcmp(w->tok[i], "log")) {
            s.log = true;
            if (i + 1 < w->n) {
                message_of(w, i + 1, s.message, sizeof(s.message));
                if (!compile_message(&s, out, len))
                    return false;
            }
            break;
        } else {
            int r = option(&s, w, &i, out, len);
            if (r < 0)
                return false;
            if (!r)
                return fail(out, len, "break does not know \"%s\".", w->tok[i]);
        }
    }
    *sp = s;
    return true;
}

static bool parse_watch(int client, const words_t *w, stop_t *sp, char *out, size_t len)
{
    if (w->n < 2)
        return fail(out, len, "%s", "watch needs a variable or an address.");
    stop_t s = {.kind = PICOCALC_SIM_STOP_WATCH, .client = client, .access = ACC_WRITE, .cond = IF_ANY,
                .enabled = true, .core = -1};
    if (!watch_target(w->tok[1], &s.addr, &s.len, out, len))
        return false;
    uint32_t given;
    for (int i = 2; i < w->n; i++) {
        const char *t = w->tok[i];
        int r;
        if (!strcmp(t, "write"))
            s.access = ACC_WRITE;
        else if (!strcmp(t, "read"))
            s.access = ACC_READ;
        else if (!strcmp(t, "access"))
            s.access = ACC_WRITE | ACC_READ;
        else if (!strcmp(t, "changes"))
            s.cond = IF_CHANGES;
        else if (t[0] == '=' && number(t + 1, &s.value))
            s.cond = IF_EQUALS;
        else if ((r = option(&s, w, &i, out, len)) < 0)
            return false;
        else if (r)
            continue;
        else if (number(t, &given) && given >= 1 && given <= 0x10000)
            s.len = given, s.len_given = true;
        else
            return fail(out, len, "watch does not know \"%s\".", t);
    }
    if (!s.len)
        s.len = 4;
    if (s.cond == IF_EQUALS && s.len > 4)
        return fail(out, len, "%s", "A watch compares a value of at most 4 bytes.");
    if (s.cond == IF_CHANGES && !(s.access & ACC_WRITE))
        return fail(out, len, "%s", "Only a write can change a value: watch writes or accesses.");
    snprintf(s.expr, sizeof(s.expr), "%s", w->tok[1]);
    *sp = s;
    return true;
}

// A stack stop's lowest addresses: the one given, for the core given with it, or else those the
// firmware's names give for each core the stop applies to.
static bool stack_limits(stop_t *s, uint32_t lowest, char *out, size_t len)
{
    if (s->expr[0]) {
        if (s->core < 0)
            return fail(out, len, "Say which core's stack ends at %s: core 0 or core 1.", s->expr);
        s->limit[s->core] = lowest;
        if (!lowest)
            return fail(out, len, "%s", "A stack cannot end at address 0.");
        return true;
    }
    const elf_symbols_t *syms = debug_symbols();
    for (int core = 0; core < 2; core++)
        if (s->core < 0 || s->core == core)
            s->limit[core] = syms->stack_bottom[core];
    if (s->limit[0] || s->limit[1])
        return true;
    if (syms->count)
        return fail(out, len, "%s",
                    "The firmware's names give no stack here: __StackBottom or __StackOneBottom is missing, or the "
                    "stack between it and its top has no size, as core 1's has in firmware that does not start core 1 "
                    "with multicore_launch_core1. Give the lowest address the stack may use and its core, as in "
                    "on stack-overflow 0x20081800 core 0.");
    return fail(out, len, "%s",
                "Where the stack ends is not known without the firmware's names, __StackBottom and __StackOneBottom: "
                "load its ELF file with symbols, or give the lowest address the stack may use and its core, as in "
                "on stack-overflow 0x20081800 core 0.");
}

static bool parse_on(int client, const words_t *w, stop_t *sp, char *out, size_t len)
{
    int kind = w->n >= 2 ? event_kind(w->tok[1]) : -1;
    if (kind < 0)
        return fail(out, len, "%s", "on needs sd-write, sd-read, net-connect, fault, stack-overflow or null-pointer.");
    stop_t s = {.kind = kind, .client = client, .addr = 0, .len = UINT32_MAX, .enabled = true, .core = -1};
    int numbers = 0;
    uint32_t lowest = 0;
    for (int i = 2; i < w->n; i++) {
        char *t = w->tok[i];
        uint32_t v;
        int r = option(&s, w, &i, out, len);
        if (r < 0)
            return false;
        if (r)
            continue;
        if ((kind == PICOCALC_SIM_STOP_SD_WRITE || kind == PICOCALC_SIM_STOP_SD_READ) && numbers < 2 && number(t, &v)) {
            if (numbers++ == 0)
                s.addr = s.len = v;
            else
                s.len = v;
        } else if (kind == PICOCALC_SIM_STOP_NET_CONNECT && !s.host[0] && !s.port) {
            char *colon = strrchr(t, ':');
            if (colon) {
                *colon = 0;
                uint32_t port;
                if (!number(colon + 1, &port) || !port || port > 65535)
                    return fail(out, len, "\"%s\" is not a port.", colon + 1);
                s.port = (uint16_t)port;
            }
            snprintf(s.host, sizeof(s.host), "%s", t);
        } else if (kind == PICOCALC_SIM_STOP_STACK && !s.expr[0]) {
            if (!address(t, &lowest, out, len))
                return false;
            snprintf(s.expr, sizeof(s.expr), "%s", t);
        } else {
            return fail(out, len, "on does not know \"%s\".", t);
        }
    }
    if (s.addr > s.len)
        return fail(out, len, "%s", "The first block comes after the last.");
    if (kind == PICOCALC_SIM_STOP_STACK && !stack_limits(&s, lowest, out, len))
        return false;
    *sp = s;
    return true;
}

static bool parse_stop(int client, const words_t *w, stop_t *s, char *out, size_t len)
{
    const char *c = w->tok[0];
    if (!strcmp(c, "break"))
        return parse_break(client, w, s, out, len);
    if (!strcmp(c, "watch"))
        return parse_watch(client, w, s, out, len);
    return parse_on(client, w, s, out, len);
}

static bool cmd_add(int client, const words_t *w, char *out, size_t len)
{
    // Large for the stack, and only used with the lock held.
    static stop_t s;
    if (!parse_stop(client, w, &s, out, len) || !add(&s, out, len))
        return false;
    said(out, len, &stops[nstops - 1], "Added");
    return true;
}

void debug_stops_resymbol(void)
{
    // Large for the stack, and only used with the lock held.
    static words_t w;
    static stop_t t;
    for (int i = 0; i < nstops; i++) {
        stop_t *s = &stops[i];
        char line[512], err[256];
        command_of(s, line, sizeof(line));
        split(&w, line);
        if (!parse_stop(s->client, &w, &t, err, sizeof(err))) {
            picocalc_sim_log("%s kept where it was: %s", line, err);
            continue;
        }
        t.id = s->id;
        t.hits = s->hits;
        t.spent = s->spent;
        // What a stack stop has seen still holds while its stacks end where they did.
        if (!memcmp(t.limit, s->limit, sizeof(t.limit))) {
            memcpy(t.low, s->low, sizeof(t.low));
            memcpy(t.below, s->below, sizeof(t.below));
        }
        *s = t;
    }
    changed();
}

// clear, unwatch and off: the client's breakpoints at an address, its watches at one, or its
// stops of a kind; or with all, every one of them.
static bool cmd_off(int client, const words_t *w, char *out, size_t len, int kind)
{
    uint32_t addr = 0, extent;
    bool all = w->n >= 2 && !strcmp(w->tok[1], "all");
    const char *one = "stop", *many = "stops";
    if (kind == PICOCALC_SIM_STOP_WATCH) {
        if (w->n < 2)
            return fail(out, len, "%s", "unwatch needs a variable, an address or all.");
        if (!all && !watch_target(w->tok[1], &addr, &extent, out, len))
            return false;
        one = "watch";
        many = "watches";
    } else if (kind == PICOCALC_SIM_STOP_CODE) {
        if (w->n < 2)
            return fail(out, len, "%s", "clear needs an address, a function or all.");
        if (!all && !address(w->tok[1], &addr, out, len))
            return false;
        addr &= ~1u;
        one = "breakpoint";
        many = "breakpoints";
    } else if (!all && (w->n < 2 || (kind = event_kind(w->tok[1])) < 0)) {
        return fail(out, len, "%s",
                    "off needs sd-write, sd-read, net-connect, fault, stack-overflow, null-pointer or all.");
    }
    bool by_addr = !all && (kind == PICOCALC_SIM_STOP_WATCH || kind == PICOCALC_SIM_STOP_CODE);
    int gone = 0;
    for (int i = 0; i < nstops;) {
        const stop_t *s = &stops[i];
        if (s->client == client && (kind < 0 || s->kind == kind) && (!by_addr || s->addr == addr)) {
            remove_at(i);
            gone++;
        } else {
            i++;
        }
    }
    changed();
    snprintf(out, len, "Removed %d %s.", gone, gone == 1 ? one : many);
    return true;
}

static bool cmd_remove(int client, const words_t *w, char *out, size_t len)
{
    uint32_t id;
    if (w->n < 2 || !number(w->tok[1], &id))
        return fail(out, len, "%s", "remove needs a stop's number.");
    for (int i = 0; i < nstops; i++)
        if (stops[i].client == client && stops[i].id == (int)id) {
            said(out, len, &stops[i], "Removed");
            remove_at(i);
            changed();
            return true;
        }
    return fail(out, len, "There is no stop %s.", w->tok[1]);
}

static bool cmd_enable(int client, const words_t *w, char *out, size_t len, bool on)
{
    uint32_t id = 0;
    bool all = w->n >= 2 && !strcmp(w->tok[1], "all");
    if (!all && (w->n < 2 || !number(w->tok[1], &id)))
        return fail(out, len, "%s", on ? "enable needs a stop's number or all." : "disable needs a stop's number or all.");
    int found = 0, done = 0;
    bool ok = true;
    for (int i = 0; i < nstops && ok; i++) {
        stop_t *s = &stops[i];
        if (s->client != client || (!all && s->id != (int)id))
            continue;
        found++;
        if (s->enabled == on)
            continue;
        if (on && s->kind == PICOCALC_SIM_STOP_CODE && !debug_breakpoint(DEBUG_STOPS, s->addr, true)) {
            ok = fail(out, len, "%s", NO_ROOM);
            break;
        }
        s->enabled = on;
        done++;
        if (!all)
            said(out, len, s, on ? "Enabled" : "Disabled");
    }
    changed();
    if (!ok)
        return false;
    if (!all && !found)
        return fail(out, len, "There is no stop %s.", w->tok[1]);
    if (all)
        snprintf(out, len, "%s %d stop%s.", on ? "Enabled" : "Disabled", done, done == 1 ? "" : "s");
    else if (!done)
        for (int i = 0; i < nstops; i++)
            if (stops[i].client == client && stops[i].id == (int)id)
                said(out, len, &stops[i], on ? "Already enabled" : "Already disabled");
    return true;
}

static void list(int client, char *out, size_t len)
{
    size_t at = 0;
    out[0] = 0;
    for (int i = 0; i < nstops && at + 1 < len; i++) {
        if (stops[i].client != client || stops[i].spent)
            continue;
        char text[400];
        sentence(&stops[i], text, sizeof(text));
        uint32_t hits = stops[i].hits;
        int n = snprintf(out + at, len - at, "%d: %s, %u hit%s\n", stops[i].id, text, (unsigned)hits,
                         hits == 1 ? "" : "s");
        if (n < 0)
            break;
        at += (size_t)n;
    }
    if (!at)
        snprintf(out, len, "No stops are set.\n");
}

static uint64_t first_hit(void)
{
    uint64_t oldest = hit_seq > HIT_LOG ? hit_seq - HIT_LOG + 1 : 1;
    return hits_cleared + 1 > oldest ? hits_cleared + 1 : oldest;
}

static bool cmd_events(const words_t *w, char *out, size_t len)
{
    FILE *f = NULL;
    if (w->n >= 2 && !(f = fopen(w->tok[1], "w")))
        return fail(out, len, "Cannot write %s.", w->tok[1]);
    size_t at = 0;
    out[0] = 0;
    uint64_t count = 0;
    for (uint64_t seq = first_hit(); seq <= hit_seq; seq++, count++) {
        const picocalc_sim_dbg_hit_t *h = &hit_log[(seq - 1) % HIT_LOG];
        char line[240];
        snprintf(line, sizeof(line), "%llu.%06llu %s\n", (unsigned long long)(h->us / 1000000),
                 (unsigned long long)(h->us % 1000000), h->text);
        if (f) {
            fputs(line, f);
        } else if (at + strlen(line) < len) {
            memcpy(out + at, line, strlen(line) + 1);
            at += strlen(line);
        }
    }
    if (f) {
        fclose(f);
        snprintf(out, len, "Wrote %llu event%s to %s.", (unsigned long long)count, count == 1 ? "" : "s", w->tok[1]);
    } else if (!count) {
        snprintf(out, len, "No stop has fired.\n");
    }
    return true;
}

static bool cmd_symbols(const char *arg, char *out, size_t len)
{
    char path[4096];
    arg += strspn(arg, " \t");
    size_t n = strlen(arg);
    while (n && isspace((unsigned char)arg[n - 1]))
        n--;
    if (n >= 2 && (arg[0] == '"' || arg[0] == '\'') && arg[n - 1] == arg[0]) {
        arg++;
        n -= 2;
    }
    snprintf(path, sizeof(path), "%.*s", (int)n, arg);
    if (path[0])
        return debug_load_symbols(path, out, len);
    size_t variables, functions = debug_symbols_file(path, sizeof(path), &variables);
    int at;
    if (!path[0])
        at = snprintf(out, len, "No symbols: names come from the firmware's ELF file, which symbols FILE loads.");
    else
        at = snprintf(out, len, "%zu functions and %zu variables from %s.", functions, variables, path);
    char image_name[256];
    if (debug_other_code(image_name, sizeof(image_name)) && at >= 0 && (size_t)at < len)
        snprintf(out + at, len - (size_t)at,
                 " The code running from flash is not %s's, as when a loader has started an app from the SD card.",
                 image_name);
    return true;
}

static bool cmd_backtrace(const words_t *w, char *out, size_t len)
{
    int core = w->n > 1 ? atoi(w->tok[1]) : 0;
    if (w->n > 2 || (w->n > 1 && strcmp(w->tok[1], "0") && strcmp(w->tok[1], "1")))
        return fail(out, len, "%s", "backtrace takes a core, 0 or 1.");
    if (!debug_halted(NULL))
        return fail(out, len, "%s", "The machine is running; halt it to see the calls.");
    static picocalc_sim_dbg_frame_t frames[64];
    int n = picocalc_sim_dbg_calls(core, frames, 64);
    size_t at = 0;
    out[0] = '\0';
    for (int i = 0; i < n && at < len; i++) {
        char line[256];
        int k = snprintf(out + at, len - at, "%s\n",
                         picocalc_sim_dbg_frame_text(i, &frames[i], i ? &frames[i - 1] : NULL, line, sizeof(line)));
        if (k < 0)
            break;
        at += (size_t)k;
    }
    return true;
}

bool debug_stop_command(int client, const char *line, char *out, size_t outlen)
{
    // Reading an ELF file is done without the machine's lock.
    const char *p = line + strspn(line, " \t");
    if (!strncmp(p, "symbols", 7) && (!p[7] || isspace((unsigned char)p[7])))
        return cmd_symbols(p + 7, out, outlen);
    // Large for the stack, and only used with the lock held.
    static words_t w;
    picocalc_sim_machine_lock();
    split(&w, line);
    const char *c = w.n ? w.tok[0] : "";
    bool ok;
    if (!w.n)
        ok = fail(out, outlen, "%s", "No command was given.");
    else if (!strcmp(c, "break") || !strcmp(c, "watch") || !strcmp(c, "on"))
        ok = cmd_add(client, &w, out, outlen);
    else if (!strcmp(c, "clear"))
        ok = cmd_off(client, &w, out, outlen, PICOCALC_SIM_STOP_CODE);
    else if (!strcmp(c, "unwatch"))
        ok = cmd_off(client, &w, out, outlen, PICOCALC_SIM_STOP_WATCH);
    else if (!strcmp(c, "off"))
        ok = cmd_off(client, &w, out, outlen, -1);
    else if (!strcmp(c, "remove"))
        ok = cmd_remove(client, &w, out, outlen);
    else if (!strcmp(c, "enable") || !strcmp(c, "disable"))
        ok = cmd_enable(client, &w, out, outlen, c[0] == 'e');
    else if (!strcmp(c, "stops"))
        ok = (list(client, out, outlen), true);
    else if (!strcmp(c, "events"))
        ok = cmd_events(&w, out, outlen);
    else if (!strcmp(c, "print"))
        ok = cmd_print(&w, out, outlen);
    else if (!strcmp(c, "backtrace") || !strcmp(c, "bt"))
        ok = cmd_backtrace(&w, out, outlen);
    else if (!strcmp(c, "profile")) {
        char file[512] = "";
        if (w.n > 2)
            text_of(&w, 2, w.n, file, sizeof(file));
        ok = profile_command(w.n - 1, w.tok + 1, file, out, outlen);
    } else if (!strcmp(c, "history")) {
        // The file is all that follows write or full, since its path can have spaces in it.
        char file[512] = "";
        int last = 1;
        while (last < w.n && strcmp(w.tok[last], "write") && strcmp(w.tok[last], "full"))
            last++;
        if (last + 1 < w.n)
            text_of(&w, last + 1, w.n, file, sizeof(file));
        ok = history_command(last < w.n ? last : w.n - 1, w.tok + 1, file, out, outlen);
    } else {
        ok = fail(out, outlen, "There is no stop command \"%s\".", c);
    }
    picocalc_sim_machine_unlock();
    return ok;
}

bool debug_gdb_watch(bool set, uint32_t addr, uint32_t len, int access)
{
    if (!len || access < 1 || access > 3)
        return false;
    picocalc_sim_machine_lock();
    bool ok = false;
    if (set) {
        stop_t s = {.kind = PICOCALC_SIM_STOP_WATCH, .client = DEBUG_GDB, .access = (unsigned)access, .addr = addr,
                    .len = len, .len_given = true, .enabled = true, .core = -1};
        snprintf(s.expr, sizeof(s.expr), "%08x", (unsigned)addr);
        char out[128];
        ok = add(&s, out, sizeof(out));
    } else {
        for (int i = 0; i < nstops && !ok; i++) {
            const stop_t *s = &stops[i];
            if (s->client == DEBUG_GDB && s->kind == PICOCALC_SIM_STOP_WATCH && s->addr == addr && s->len == len &&
                s->access == (unsigned)access) {
                remove_at(i);
                changed();
                ok = true;
            }
        }
    }
    picocalc_sim_machine_unlock();
    return ok;
}

void debug_stops_drop(int client)
{
    picocalc_sim_machine_lock();
    for (int i = 0; i < nstops;)
        if (stops[i].client == client)
            remove_at(i);
        else
            i++;
    changed();
    picocalc_sim_machine_unlock();
}

const char *debug_stop_reason(void)
{
    return reason[0] ? reason : NULL;
}

bool debug_stop_gdb_watch(uint32_t *addr, int *access)
{
    if (!gdb_watch_hit)
        return false;
    *addr = gdb_watch_addr;
    *access = gdb_watch_access;
    return true;
}

void debug_stop_reason_clear(void)
{
    reason[0] = 0;
    gdb_watch_hit = false;
}

// ---------------------------------------------------------------------------------------------
// The window's side

int picocalc_sim_dbg_stops(picocalc_sim_dbg_stop_t *out, int max)
{
    picocalc_sim_machine_lock();
    int n = 0;
    for (int i = 0; i < nstops; i++)
        if (stops[i].client == DEBUG_WINDOW && !stops[i].spent) {
            if (n < max)
                describe(&stops[i], &out[n]);
            n++;
        }
    picocalc_sim_machine_unlock();
    return n;
}

bool picocalc_sim_dbg_remove_stop(const picocalc_sim_dbg_stop_t *s)
{
    char cmd[32], out[512];
    snprintf(cmd, sizeof(cmd), "remove %d", s->id);
    return debug_stop_command(DEBUG_WINDOW, cmd, out, sizeof(out));
}

bool picocalc_sim_dbg_enable_stop(int id, bool on, char *out, size_t len)
{
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "%s %d", on ? "enable" : "disable", id);
    return debug_stop_command(DEBUG_WINDOW, cmd, out, len);
}

bool picocalc_sim_dbg_breakpoint(uint32_t addr, bool set)
{
    char cmd[32], out[512];
    snprintf(cmd, sizeof(cmd), "%s %08x", set ? "break" : "clear", (unsigned)(addr & ~1u));
    return debug_stop_command(DEBUG_WINDOW, cmd, out, sizeof(out));
}

int picocalc_sim_dbg_breakpoints(uint32_t *addrs, int max)
{
    picocalc_sim_machine_lock();
    int n = 0;
    for (int i = 0; i < nstops; i++)
        if (stops[i].client == DEBUG_WINDOW && stops[i].kind == PICOCALC_SIM_STOP_CODE && !stops[i].spent) {
            if (n < max)
                addrs[n] = stops[i].addr;
            n++;
        }
    picocalc_sim_machine_unlock();
    return n;
}

bool picocalc_sim_dbg_command(const char *line, char *out, size_t len)
{
    return debug_stop_command(DEBUG_WINDOW, line, out, len);
}

int picocalc_sim_dbg_hits(uint64_t after, picocalc_sim_dbg_hit_t *out, int max)
{
    picocalc_sim_machine_lock();
    int n = 0;
    uint64_t seq = first_hit();
    if (seq <= after)
        seq = after + 1;
    for (; seq <= hit_seq && n < max; seq++)
        out[n++] = hit_log[(seq - 1) % HIT_LOG];
    picocalc_sim_machine_unlock();
    return n;
}

void picocalc_sim_dbg_clear_hits(void)
{
    picocalc_sim_machine_lock();
    hits_cleared = hit_seq;
    picocalc_sim_machine_unlock();
}
