#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chip.h"
#include "debug.h"
#include "elf.h"
#include "picocalc-sim/debugger.h"
#include "picocalc-sim/sim.h"

// The stops besides code breakpoints that emu/debug.h describes. They are changed and read only
// with the machine's lock held, and they outlive the chip, as breakpoints do, so that a restart
// keeps them.

#define MAX_STOPS 64
#define HIT_LOG 2048

enum { ACC_WRITE = 1, ACC_READ = 2 };
enum { IF_ANY, IF_CHANGES, IF_EQUALS };

typedef struct {
    int id, kind, client;
    unsigned access, cond;
    bool log;
    // A watch's range and the value it waits for; an SD stop's first and last block.
    uint32_t addr, len, value;
    // A network stop's host, as a dotted address or a name, and port; empty and 0 for any.
    char host[64];
    uint16_t port;
    // The address as it was given, for the list.
    char expr[64];
    uint32_t hits;
} stop_t;

static stop_t stops[MAX_STOPS];
static int nstops, next_id = 1;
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

// The pages a watch covers go back into the tables, or come out, and translated code goes too, as
// it may read a literal from SRAM straight from the page it was built against.
static void changed(void)
{
    chip_t *m = debug_chip();
    if (!m)
        return;
    chip_rebuild_pages(m);
    m->code_flush = true;
}

void debug_stops_pages(chip_t *m)
{
    m->watching = m->fault_stop = false;
    for (int i = 0; i < nstops; i++) {
        const stop_t *s = &stops[i];
        if (s->kind == PICOCALC_SIM_STOP_FAULT)
            m->fault_stop = true;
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

static void record(const chip_t *m, const char *text)
{
    picocalc_sim_dbg_hit_t *h = &hit_log[hit_seq % HIT_LOG];
    h->seq = ++hit_seq;
    h->us = m ? m->now / PS_PER_US : 0;
    snprintf(h->text, sizeof(h->text), "%s", text);
}

// Logs what happened, then halts the machine if any stop that matched is set to. A core's own
// access stops that core after the instruction making it, as a hardware watchpoint does; anything
// else stops the machine at the end of the slice running.
static void fire(chip_t *m, cpu_t *c, const char *text, bool halt, const stop_t *gdb_watch)
{
    record(m, text);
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

// Reading memory for a watch's sake must leave the access it is part of as it was.
static uint32_t peek(chip_t *m, cpu_t *c, uint32_t addr, int size, bool *ok)
{
    cpu_t *core = m->access_core;
    uint32_t seccfg = m->access_seccfg;
    uint32_t v = peek_read(c ? c : &m->core[0], addr, size, ok);
    m->access_core = core;
    m->access_seccfg = seccfg;
    return v;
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
            byte = peek(m, c, a, 1, &ok);
            if (!ok)
                return false;
        }
        value |= byte << (8 * i);
    }
    *out = value;
    return true;
}

void debug_watch_access(chip_t *m, cpu_t *c, uint32_t addr, int size, uint32_t v, bool write)
{
    bool matched = false, halt = false, old_ok = false, old_read = false;
    uint32_t old = 0;
    const stop_t *gdb_watch = NULL;
    for (int i = 0; i < nstops; i++) {
        stop_t *s = &stops[i];
        if (s->kind != PICOCALC_SIM_STOP_WATCH || !(s->access & (write ? ACC_WRITE : ACC_READ)))
            continue;
        if ((uint64_t)addr + (uint64_t)size <= s->addr || (uint64_t)addr >= (uint64_t)s->addr + s->len)
            continue;
        if (write && !old_read) {
            old = peek(m, c, addr, size, &old_ok);
            old_read = true;
        }
        if (s->cond == IF_CHANGES && write && old_ok && old == v)
            continue;
        uint32_t now;
        if (s->cond == IF_EQUALS && (!watched_value(m, c, s, addr, size, v, write, &now) || now != s->value))
            continue;
        s->hits++;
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
    fire(m, c, text, halt, gdb_watch);
}

void debug_breakpoint_hit(cpu_t *c, uint32_t pc)
{
    char fn[96], text[200];
    snprintf(text, sizeof(text), "core %d reached a breakpoint at %08x%s", c->id, (unsigned)pc,
             note(pc, fn, sizeof(fn)));
    record(c->m, text);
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
    for (int i = 0; i < nstops; i++)
        if (stops[i].kind == PICOCALC_SIM_STOP_FAULT) {
            stops[i].hits++;
            matched = true;
            halt |= !stops[i].log;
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
    fire(c->m, lockup ? NULL : c, text, halt, NULL);
}

void picocalc_sim_dbg_sd_block(bool write, uint32_t block)
{
    picocalc_sim_machine_lock();
    int kind = write ? PICOCALC_SIM_STOP_SD_WRITE : PICOCALC_SIM_STOP_SD_READ;
    bool matched = false, halt = false;
    for (int i = 0; i < nstops; i++) {
        stop_t *s = &stops[i];
        if (s->kind == kind && block >= s->addr && block <= s->len) {
            s->hits++;
            matched = true;
            halt |= !s->log;
        }
    }
    chip_t *m = debug_chip();
    if (matched && m) {
        char text[64];
        snprintf(text, sizeof(text), "SD card: %s block %u", write ? "wrote" : "read", (unsigned)block);
        fire(m, NULL, text, halt, NULL);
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
        if (s->kind == PICOCALC_SIM_STOP_NET_CONNECT && (!s->port || s->port == port) &&
            host_matches(s->host, ip, name)) {
            s->hits++;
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
        fire(m, NULL, text, halt, NULL);
    }
    picocalc_sim_machine_unlock();
}

// ---------------------------------------------------------------------------------------------
// The list

static bool add(const stop_t *s, char *out, size_t len)
{
    if (nstops == MAX_STOPS)
        return fail(out, len, "%s", "No room for another stop.");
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

static void describe(const stop_t *s, picocalc_sim_dbg_stop_t *d)
{
    memset(d, 0, sizeof(*d));
    d->id = s->id;
    d->kind = s->kind;
    d->addr = s->addr;
    d->log = s->log;
    d->hits = s->hits;
    switch (s->kind) {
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
        snprintf(d->what, sizeof(d->what), "any core");
        snprintf(d->when, sizeof(d->when), "fault taken");
        break;
    }
}

static const char *kind_word(int kind)
{
    switch (kind) {
    case PICOCALC_SIM_STOP_WATCH: return "watch";
    case PICOCALC_SIM_STOP_SD_WRITE: return "sd-write";
    case PICOCALC_SIM_STOP_SD_READ: return "sd-read";
    case PICOCALC_SIM_STOP_NET_CONNECT: return "net-connect";
    case PICOCALC_SIM_STOP_FAULT: return "fault";
    default: return "?";
    }
}

static int kind_of(const char *word)
{
    for (int k = PICOCALC_SIM_STOP_WATCH; k <= PICOCALC_SIM_STOP_FAULT; k++)
        if (!strcmp(word, kind_word(k)))
            return k;
    return -1;
}

// A stop as the text commands show it; only a watch's "when" says more than its kind does.
static void sentence(const stop_t *s, char *out, size_t len)
{
    picocalc_sim_dbg_stop_t d;
    describe(s, &d);
    const char *action = s->log ? "logs" : "halts";
    if (s->kind == PICOCALC_SIM_STOP_WATCH)
        snprintf(out, len, "watch %s, %s; %s", d.what, d.when, action);
    else if (s->kind == PICOCALC_SIM_STOP_FAULT)
        snprintf(out, len, "fault on any core; %s", action);
    else
        snprintf(out, len, "%s %s; %s", kind_word(s->kind), d.what, action);
}

static void said(char *out, size_t len, const stop_t *s, const char *verb)
{
    char text[256];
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

static bool cmd_watch(int client, char **tok, int n, char *out, size_t len)
{
    if (n < 2)
        return fail(out, len, "%s", "watch needs an address, register or variable.");
    stop_t s = {.kind = PICOCALC_SIM_STOP_WATCH, .client = client, .access = ACC_WRITE, .cond = IF_ANY};
    if (!picocalc_sim_dbg_address(0, tok[1], &s.addr))
        return fail(out, len, "\"%s\" is not an address, register or symbol.", tok[1]);
    uint32_t sym_addr, sym_size, given = 0;
    bool func;
    if (elf_symbol_find(debug_symbols(), tok[1], &sym_addr, &sym_size, &func) && !func && sym_size)
        s.len = sym_size;
    for (int i = 2; i < n; i++) {
        if (!strcmp(tok[i], "write"))
            s.access = ACC_WRITE;
        else if (!strcmp(tok[i], "read"))
            s.access = ACC_READ;
        else if (!strcmp(tok[i], "access"))
            s.access = ACC_WRITE | ACC_READ;
        else if (!strcmp(tok[i], "changes"))
            s.cond = IF_CHANGES;
        else if (tok[i][0] == '=' && number(tok[i] + 1, &s.value))
            s.cond = IF_EQUALS;
        else if (!strcmp(tok[i], "log"))
            s.log = true;
        else if (!strcmp(tok[i], "halt"))
            s.log = false;
        else if (number(tok[i], &given) && given >= 1 && given <= 0x10000)
            s.len = given;
        else
            return fail(out, len, "watch does not know \"%s\".", tok[i]);
    }
    if (!s.len)
        s.len = 4;
    if (s.cond == IF_EQUALS && s.len > 4)
        return fail(out, len, "%s", "A watch compares a value of at most 4 bytes.");
    if (s.cond == IF_CHANGES && !(s.access & ACC_WRITE))
        return fail(out, len, "%s", "Only a write can change a value: watch writes or accesses.");
    snprintf(s.expr, sizeof(s.expr), "%s", tok[1]);
    if (!add(&s, out, len))
        return false;
    said(out, len, &stops[nstops - 1], "Added");
    return true;
}

static bool cmd_on(int client, char **tok, int n, char *out, size_t len)
{
    int kind = n >= 2 ? kind_of(tok[1]) : -1;
    if (kind < 0 || kind == PICOCALC_SIM_STOP_WATCH)
        return fail(out, len, "%s", "on needs sd-write, sd-read, net-connect or fault.");
    stop_t s = {.kind = kind, .client = client, .addr = 0, .len = UINT32_MAX};
    int numbers = 0;
    for (int i = 2; i < n; i++) {
        uint32_t v;
        if (!strcmp(tok[i], "log")) {
            s.log = true;
        } else if (!strcmp(tok[i], "halt")) {
            s.log = false;
        } else if ((kind == PICOCALC_SIM_STOP_SD_WRITE || kind == PICOCALC_SIM_STOP_SD_READ) && numbers < 2 &&
                   number(tok[i], &v)) {
            if (numbers++ == 0)
                s.addr = s.len = v;
            else
                s.len = v;
        } else if (kind == PICOCALC_SIM_STOP_NET_CONNECT && !s.host[0] && !s.port) {
            char *colon = strrchr(tok[i], ':');
            if (colon) {
                *colon = 0;
                uint32_t port;
                if (!number(colon + 1, &port) || !port || port > 65535)
                    return fail(out, len, "\"%s\" is not a port.", colon + 1);
                s.port = (uint16_t)port;
            }
            snprintf(s.host, sizeof(s.host), "%s", tok[i]);
        } else {
            return fail(out, len, "on does not know \"%s\".", tok[i]);
        }
    }
    if (s.addr > s.len)
        return fail(out, len, "%s", "The first block comes after the last.");
    if (!add(&s, out, len))
        return false;
    said(out, len, &stops[nstops - 1], "Added");
    return true;
}

static bool cmd_off(int client, char **tok, int n, char *out, size_t len, bool watches)
{
    int kind = -1;
    uint32_t addr = 0;
    bool all = n >= 2 && !strcmp(tok[1], "all");
    if (watches) {
        if (n < 2)
            return fail(out, len, "%s", "unwatch needs an address or all.");
        if (!all && !picocalc_sim_dbg_address(0, tok[1], &addr))
            return fail(out, len, "\"%s\" is not an address, register or symbol.", tok[1]);
        kind = PICOCALC_SIM_STOP_WATCH;
    } else if (!all && (n < 2 || (kind = kind_of(tok[1])) < 0 || kind == PICOCALC_SIM_STOP_WATCH)) {
        return fail(out, len, "%s", "off needs sd-write, sd-read, net-connect, fault or all.");
    }
    int gone = 0;
    for (int i = 0; i < nstops;) {
        const stop_t *s = &stops[i];
        if (s->client == client && (kind < 0 || s->kind == kind) && (!watches || all || s->addr == addr)) {
            remove_at(i);
            gone++;
        } else {
            i++;
        }
    }
    changed();
    snprintf(out, len, "Removed %d stop%s.", gone, gone == 1 ? "" : "s");
    return true;
}

static bool cmd_remove(int client, char **tok, int n, char *out, size_t len)
{
    uint32_t id;
    if (n < 2 || !number(tok[1], &id))
        return fail(out, len, "%s", "remove needs a stop's number.");
    for (int i = 0; i < nstops; i++)
        if (stops[i].client == client && stops[i].id == (int)id) {
            said(out, len, &stops[i], "Removed");
            remove_at(i);
            changed();
            return true;
        }
    return fail(out, len, "There is no stop %s.", tok[1]);
}

static void list(int client, char *out, size_t len)
{
    size_t at = 0;
    out[0] = 0;
    for (int i = 0; i < nstops && at + 1 < len; i++) {
        if (stops[i].client != client)
            continue;
        char text[256];
        sentence(&stops[i], text, sizeof(text));
        uint32_t hits = stops[i].hits;
        int w = snprintf(out + at, len - at, "%d: %s, %u hit%s\n", stops[i].id, text, (unsigned)hits,
                         hits == 1 ? "" : "s");
        if (w < 0)
            break;
        at += (size_t)w;
    }
    if (!at)
        snprintf(out, len, "No stops are set.\n");
}

static uint64_t first_hit(void)
{
    uint64_t oldest = hit_seq > HIT_LOG ? hit_seq - HIT_LOG + 1 : 1;
    return hits_cleared + 1 > oldest ? hits_cleared + 1 : oldest;
}

static bool cmd_events(char **tok, int n, char *out, size_t len)
{
    FILE *f = NULL;
    if (n >= 2 && !(f = fopen(tok[1], "w")))
        return fail(out, len, "Cannot write %s.", tok[1]);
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
        snprintf(out, len, "Wrote %llu event%s to %s.", (unsigned long long)count, count == 1 ? "" : "s", tok[1]);
    } else if (!count) {
        snprintf(out, len, "No stop has fired.\n");
    }
    return true;
}

bool debug_stop_command(int client, const char *line, char *out, size_t outlen)
{
    char buf[256];
    char *tok[16];
    int n = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *p = buf; *p && n < 16;) {
        while (isspace((unsigned char)*p))
            *p++ = 0;
        if (!*p)
            break;
        tok[n++] = p;
        while (*p && !isspace((unsigned char)*p))
            p++;
    }
    if (!n)
        return fail(out, outlen, "%s", "No command was given.");
    picocalc_sim_machine_lock();
    bool ok;
    if (!strcmp(tok[0], "watch"))
        ok = cmd_watch(client, tok, n, out, outlen);
    else if (!strcmp(tok[0], "unwatch"))
        ok = cmd_off(client, tok, n, out, outlen, true);
    else if (!strcmp(tok[0], "on"))
        ok = cmd_on(client, tok, n, out, outlen);
    else if (!strcmp(tok[0], "off"))
        ok = cmd_off(client, tok, n, out, outlen, false);
    else if (!strcmp(tok[0], "remove"))
        ok = cmd_remove(client, tok, n, out, outlen);
    else if (!strcmp(tok[0], "stops"))
        ok = (list(client, out, outlen), true);
    else if (!strcmp(tok[0], "events"))
        ok = cmd_events(tok, n, out, outlen);
    else
        ok = fail(out, outlen, "There is no stop command \"%s\".", tok[0]);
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
                    .len = len};
        snprintf(s.expr, sizeof(s.expr), "%08x", (unsigned)addr);
        char out[64];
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
    uint32_t bps[DEBUG_MAX_BREAKPOINTS];
    int nbp = debug_breakpoints(DEBUG_WINDOW, bps, DEBUG_MAX_BREAKPOINTS), n = 0;
    for (int i = 0; i < nbp && i < DEBUG_MAX_BREAKPOINTS; i++, n++) {
        if (n >= max)
            continue;
        picocalc_sim_dbg_stop_t *d = &out[n];
        memset(d, 0, sizeof(*d));
        d->kind = PICOCALC_SIM_STOP_CODE;
        d->addr = bps[i];
        d->hits = debug_breakpoint_hits(bps[i]);
        uint32_t off;
        const char *name = elf_symbol_at(debug_symbols(), bps[i], &off);
        if (name && off)
            snprintf(d->what, sizeof(d->what), "%.80s+0x%x (%08x)", name, (unsigned)off, (unsigned)bps[i]);
        else if (name)
            snprintf(d->what, sizeof(d->what), "%.80s (%08x)", name, (unsigned)bps[i]);
        else
            snprintf(d->what, sizeof(d->what), "%08x", (unsigned)bps[i]);
        snprintf(d->when, sizeof(d->when), "executed");
    }
    for (int i = 0; i < nstops; i++)
        if (stops[i].client == DEBUG_WINDOW) {
            if (n < max)
                describe(&stops[i], &out[n]);
            n++;
        }
    picocalc_sim_machine_unlock();
    return n;
}

bool picocalc_sim_dbg_remove_stop(const picocalc_sim_dbg_stop_t *s)
{
    if (s->kind == PICOCALC_SIM_STOP_CODE)
        return picocalc_sim_dbg_breakpoint(s->addr, false);
    char cmd[32], out[200];
    snprintf(cmd, sizeof(cmd), "remove %d", s->id);
    return debug_stop_command(DEBUG_WINDOW, cmd, out, sizeof(out));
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
