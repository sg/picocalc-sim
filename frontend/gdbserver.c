#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug.h"
#include "picocalc-sim/frontend.h"
#include "picocalc-sim/sim.h"
#include "sock.h"
#ifndef _WIN32
#include <netinet/tcp.h>
#endif

// A GDB server, standing in for a debug probe on the Pico's SWD pins with OpenOCD behind it. GDB,
// or an IDE that runs it, connects with `target remote HOST:PORT`, and can then halt, step and
// look into the machine, set breakpoints, and load an ELF file into flash. Each core is a thread,
// core 0 thread 1 and core 1 thread 2, and they halt and run together. The server has a thread of
// its own, outside the machine, so the debugger stays connected while the PicoCalc restarts.

#define POLL_MS 10
#define PACKET_SIZE 0x4000

typedef struct {
    sock_t listen_fd, fd;
    char where[64], client[64], error[160];
    bool no_ack;
    // Until GDB detaches or kills the session, which leaves the connection open until it closes.
    bool attached;
    // A continue is under way, and the stop it ends with is owed to GDB.
    bool running;
    // The thread registers are read from, and the one steps apply to.
    int thread;
    char in[2 * PACKET_SIZE + 16];
    size_t in_len;
    char last[2 * PACKET_SIZE + 16];
} server_t;

static server_t srv = {.listen_fd = SOCK_NONE, .fd = SOCK_NONE, .thread = 1};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t opened = PTHREAD_COND_INITIALIZER;
static bool thread_started;

// The registers in the order the target description lists them, which is the order of GDB's
// register numbers. d0-d15 are pairs of single-precision registers.
typedef struct {
    const char *name, *type, *feature;
    int reg, bits;
} reg_t;

#define D(n) {"d" #n, "ieee_double", "org.gnu.gdb.arm.vfp", CPU_DREG_S0 + 2 * (n), 64}

static const reg_t regs_m33[] = {
    {"r0", "int", "org.gnu.gdb.arm.m-profile", 0, 32},
    {"r1", "int", "org.gnu.gdb.arm.m-profile", 1, 32},
    {"r2", "int", "org.gnu.gdb.arm.m-profile", 2, 32},
    {"r3", "int", "org.gnu.gdb.arm.m-profile", 3, 32},
    {"r4", "int", "org.gnu.gdb.arm.m-profile", 4, 32},
    {"r5", "int", "org.gnu.gdb.arm.m-profile", 5, 32},
    {"r6", "int", "org.gnu.gdb.arm.m-profile", 6, 32},
    {"r7", "int", "org.gnu.gdb.arm.m-profile", 7, 32},
    {"r8", "int", "org.gnu.gdb.arm.m-profile", 8, 32},
    {"r9", "int", "org.gnu.gdb.arm.m-profile", 9, 32},
    {"r10", "int", "org.gnu.gdb.arm.m-profile", 10, 32},
    {"r11", "int", "org.gnu.gdb.arm.m-profile", 11, 32},
    {"r12", "int", "org.gnu.gdb.arm.m-profile", 12, 32},
    {"sp", "data_ptr", "org.gnu.gdb.arm.m-profile", CPU_DREG_SP, 32},
    {"lr", "int", "org.gnu.gdb.arm.m-profile", CPU_DREG_LR, 32},
    {"pc", "code_ptr", "org.gnu.gdb.arm.m-profile", CPU_DREG_PC, 32},
    {"xpsr", "int", "org.gnu.gdb.arm.m-profile", CPU_DREG_XPSR, 32},
    D(0), D(1), D(2), D(3), D(4), D(5), D(6), D(7), D(8), D(9), D(10), D(11), D(12), D(13), D(14), D(15),
    {"fpscr", "int", "org.gnu.gdb.arm.vfp", CPU_DREG_FPSCR, 32},
    {"msp", "data_ptr", "org.gnu.gdb.arm.m-system", CPU_DREG_MSP, 32},
    {"psp", "data_ptr", "org.gnu.gdb.arm.m-system", CPU_DREG_PSP, 32},
    {"primask", "int", "org.gnu.gdb.arm.m-system", CPU_DREG_PRIMASK, 32},
    {"basepri", "int", "org.gnu.gdb.arm.m-system", CPU_DREG_BASEPRI, 32},
    {"faultmask", "int", "org.gnu.gdb.arm.m-system", CPU_DREG_FAULTMASK, 32},
    {"control", "int", "org.gnu.gdb.arm.m-system", CPU_DREG_CONTROL, 32},
    {"msp_ns", "data_ptr", "org.gnu.gdb.arm.secext", CPU_DREG_MSP_NS, 32},
    {"psp_ns", "data_ptr", "org.gnu.gdb.arm.secext", CPU_DREG_PSP_NS, 32},
    {"msp_s", "data_ptr", "org.gnu.gdb.arm.secext", CPU_DREG_MSP_S, 32},
    {"psp_s", "data_ptr", "org.gnu.gdb.arm.secext", CPU_DREG_PSP_S, 32},
};

// The Cortex-M0+ has no FPU, BASEPRI, FAULTMASK or Security Extension.
static const reg_t regs_m0[] = {
    {"r0", "int", "org.gnu.gdb.arm.m-profile", 0, 32},
    {"r1", "int", "org.gnu.gdb.arm.m-profile", 1, 32},
    {"r2", "int", "org.gnu.gdb.arm.m-profile", 2, 32},
    {"r3", "int", "org.gnu.gdb.arm.m-profile", 3, 32},
    {"r4", "int", "org.gnu.gdb.arm.m-profile", 4, 32},
    {"r5", "int", "org.gnu.gdb.arm.m-profile", 5, 32},
    {"r6", "int", "org.gnu.gdb.arm.m-profile", 6, 32},
    {"r7", "int", "org.gnu.gdb.arm.m-profile", 7, 32},
    {"r8", "int", "org.gnu.gdb.arm.m-profile", 8, 32},
    {"r9", "int", "org.gnu.gdb.arm.m-profile", 9, 32},
    {"r10", "int", "org.gnu.gdb.arm.m-profile", 10, 32},
    {"r11", "int", "org.gnu.gdb.arm.m-profile", 11, 32},
    {"r12", "int", "org.gnu.gdb.arm.m-profile", 12, 32},
    {"sp", "data_ptr", "org.gnu.gdb.arm.m-profile", CPU_DREG_SP, 32},
    {"lr", "int", "org.gnu.gdb.arm.m-profile", CPU_DREG_LR, 32},
    {"pc", "code_ptr", "org.gnu.gdb.arm.m-profile", CPU_DREG_PC, 32},
    {"xpsr", "int", "org.gnu.gdb.arm.m-profile", CPU_DREG_XPSR, 32},
    {"msp", "data_ptr", "org.gnu.gdb.arm.m-system", CPU_DREG_MSP, 32},
    {"psp", "data_ptr", "org.gnu.gdb.arm.m-system", CPU_DREG_PSP, 32},
    {"primask", "int", "org.gnu.gdb.arm.m-system", CPU_DREG_PRIMASK, 32},
    {"control", "int", "org.gnu.gdb.arm.m-system", CPU_DREG_CONTROL, 32},
};

static const reg_t *target_regs(size_t *n)
{
    debug_target_t t = {0};
    debug_target(&t);
    if (t.rp2040) {
        *n = sizeof(regs_m0) / sizeof(regs_m0[0]);
        return regs_m0;
    }
    *n = sizeof(regs_m33) / sizeof(regs_m33[0]);
    return regs_m33;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static uint32_t parse_hex(const char **p)
{
    uint32_t v = 0;
    int d;
    while ((d = hex_digit(**p)) >= 0) {
        v = v << 4 | (uint32_t)d;
        (*p)++;
    }
    return v;
}

static size_t hex_decode(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (n < cap && hex_digit(s[0]) >= 0 && hex_digit(s[1]) >= 0) {
        out[n++] = (uint8_t)(hex_digit(s[0]) << 4 | hex_digit(s[1]));
        s += 2;
    }
    return n;
}

static void hex_encode(char *out, const uint8_t *data, size_t len)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = digits[data[i] >> 4];
        out[2 * i + 1] = digits[data[i] & 15];
    }
    out[2 * len] = 0;
}

static void send_raw(const char *data, size_t len)
{
    while (len && srv.fd != SOCK_NONE) {
        ssize_t n = sock_send(srv.fd, data, len);
        if (n < 0 && sock_again(sock_errno()))
            continue;
        if (n <= 0)
            return;
        data += n;
        len -= (size_t)n;
    }
}

static void reply(const char *body)
{
    unsigned sum = 0;
    for (const char *p = body; *p; p++)
        sum += (unsigned char)*p;
    snprintf(srv.last, sizeof(srv.last), "$%s#%02x", body, sum & 0xff);
    send_raw(srv.last, strlen(srv.last));
}

// Console output for GDB to print, as a monitor command's answer is given.
static void say(const char *text)
{
    char body[1024] = "O";
    size_t n = strlen(text);
    if (n > (sizeof(body) - 2) / 2)
        n = (sizeof(body) - 2) / 2;
    hex_encode(body + 1, (const uint8_t *)text, n);
    reply(body);
}

// Console output longer than one packet holds, sent a packet at a time.
static void say_long(const char *text)
{
    char part[500];
    for (size_t n = strlen(text); n;) {
        size_t k = n < sizeof(part) - 1 ? n : sizeof(part) - 1;
        memcpy(part, text, k);
        part[k] = 0;
        say(part);
        text += k;
        n -= k;
    }
}

// A stop at one of GDB's watchpoints names the address it watched, so GDB can tell which it was.
static void stop_reply(void)
{
    int core = 0, signal = debug_halted(&core), access;
    uint32_t addr;
    char body[96], watch[40] = "";
    srv.thread = core + 1;
    if (signal && debug_stop_gdb_watch(&addr, &access))
        snprintf(watch, sizeof(watch), "%swatch:%x;", access == 1 ? "" : access == 2 ? "r" : "a", (unsigned)addr);
    snprintf(body, sizeof(body), "T%02x%sthread:%x;", signal ? signal : 5, watch, core + 1);
    reply(body);
}

static void wait_halted(void)
{
    for (int i = 0; i < 300 && !debug_halted(NULL); i++)
        picocalc_sim_sleep_ns(POLL_MS * 1000000ull);
}

static int core_of(const char *thread)
{
    if (thread[0] == '-' || !strcmp(thread, "0"))
        return srv.thread - 1;
    const char *p = thread;
    int t = (int)parse_hex(&p);
    return t >= 1 && t <= 2 ? t - 1 : -1;
}

static void put_reg(char *out, const reg_t *r, int core)
{
    uint8_t bytes[8];
    uint32_t lo = 0, hi = 0;
    debug_read_reg(core, r->reg, &lo);
    if (r->bits == 64)
        debug_read_reg(core, r->reg + 1, &hi);
    for (int i = 0; i < 4; i++) {
        bytes[i] = (uint8_t)(lo >> (8 * i));
        bytes[4 + i] = (uint8_t)(hi >> (8 * i));
    }
    hex_encode(out, bytes, (size_t)r->bits / 8);
}

// Returns where the register's hex digits end.
static const char *set_reg(const char *in, const reg_t *r, int core)
{
    uint8_t bytes[8] = {0};
    size_t n = hex_decode(in, bytes, (size_t)r->bits / 8);
    uint32_t lo = bytes[0] | bytes[1] << 8 | bytes[2] << 16 | (uint32_t)bytes[3] << 24;
    uint32_t hi = bytes[4] | bytes[5] << 8 | bytes[6] << 16 | (uint32_t)bytes[7] << 24;
    debug_write_reg(core, r->reg, lo);
    if (r->bits == 64)
        debug_write_reg(core, r->reg + 1, hi);
    return in + 2 * n;
}

static void read_registers(void)
{
    size_t n;
    const reg_t *regs = target_regs(&n);
    static char body[1024];
    size_t at = 0;
    for (size_t i = 0; i < n; i++) {
        put_reg(body + at, &regs[i], srv.thread - 1);
        at += (size_t)regs[i].bits / 4;
    }
    reply(body);
}

static void target_xml(char *out, size_t cap)
{
    size_t n;
    const reg_t *regs = target_regs(&n);
    size_t at = (size_t)snprintf(out, cap,
                                 "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\">"
                                 "<target version=\"1.0\"><architecture>arm</architecture>");
    const char *feature = NULL;
    for (size_t i = 0; i < n && at < cap; i++) {
        if (!feature || strcmp(feature, regs[i].feature) != 0) {
            if (feature)
                at += (size_t)snprintf(out + at, cap - at, "</feature>");
            feature = regs[i].feature;
            at += (size_t)snprintf(out + at, cap - at, "<feature name=\"%s\">", feature);
        }
        at += (size_t)snprintf(out + at, cap - at, "<reg name=\"%s\" bitsize=\"%d\" type=\"%s\"/>", regs[i].name,
                               regs[i].bits, regs[i].type);
    }
    if (at < cap)
        snprintf(out + at, cap - at, "</feature></target>");
}

// Regions left out are ones GDB then refuses to touch. Flash is written with vFlashWrite, in 4 KB
// sectors as the chip erases it.
static void memory_map_xml(char *out, size_t cap)
{
    debug_target_t t = {0};
    debug_target(&t);
    snprintf(out, cap,
             "<?xml version=\"1.0\"?><!DOCTYPE memory-map PUBLIC \"+//IDN gnu.org//DTD GDB Memory Map V1.0//EN\" "
             "\"http://sourceware.org/gdb/gdb-memory-map.dtd\"><memory-map>"
             "<memory type=\"rom\" start=\"0x0\" length=\"0x%x\"/>"
             "<memory type=\"flash\" start=\"0x10000000\" length=\"0x%x\">"
             "<property name=\"blocksize\">0x1000</property></memory>"
             "<memory type=\"ram\" start=\"0x11000000\" length=\"0xf000000\"/>"
             "<memory type=\"ram\" start=\"0x20000000\" length=\"0x%x\"/>"
             "<memory type=\"ram\" start=\"0x40000000\" length=\"0x20000000\"/>"
             "<memory type=\"ram\" start=\"0xd0000000\" length=\"0x10000000\"/>"
             "<memory type=\"ram\" start=\"0xe0000000\" length=\"0x10000000\"/>"
             "</memory-map>",
             t.rom_size, t.flash_size, t.sram_size);
}

// qXfer reads: the part of a document from an offset, with 'l' once it reaches the end.
static void xfer(const char *doc, const char *args)
{
    const char *p = args;
    uint32_t off = parse_hex(&p);
    if (*p == ',')
        p++;
    uint32_t len = parse_hex(&p);
    size_t total = strlen(doc);
    if (off >= total) {
        reply("l");
        return;
    }
    if (len > PACKET_SIZE - 8)
        len = PACKET_SIZE - 8;
    static char body[PACKET_SIZE];
    size_t n = total - off < len ? total - off : len;
    // The documents hold none of the characters the binary encoding escapes.
    body[0] = off + n < total ? 'm' : 'l';
    memcpy(body + 1, doc + off, n);
    body[1 + n] = 0;
    reply(body);
}

static void monitor(const char *hex)
{
    char cmd[512] = {0};
    hex_decode(hex, (uint8_t *)cmd, sizeof(cmd) - 1);
    bool halt = !strcmp(cmd, "reset halt") || !strcmp(cmd, "reset init");
    if (halt || !strcmp(cmd, "reset") || !strcmp(cmd, "reset run")) {
        if (!debug_reset(halt))
            say("No machine is running to reset.\n");
        else
            say(halt ? "Reset, and halted at the boot ROM's first instruction.\n" : "Reset, and running.\n");
    } else if (!strcmp(cmd, "halt")) {
        say("Halted.\n");
    } else if (!strncmp(cmd, "break ", 6) || !strncmp(cmd, "clear ", 6) || !strncmp(cmd, "on ", 3) ||
               !strncmp(cmd, "off ", 4) || !strncmp(cmd, "watch ", 6) || !strncmp(cmd, "unwatch ", 8) ||
               !strncmp(cmd, "remove ", 7) || !strncmp(cmd, "enable ", 7) || !strncmp(cmd, "disable ", 8) ||
               !strcmp(cmd, "stops") || !strncmp(cmd, "events", 6) || !strncmp(cmd, "symbols", 7) ||
               !strncmp(cmd, "print ", 6) || !strncmp(cmd, "backtrace", 9) || !strncmp(cmd, "bt", 2) ||
               !strncmp(cmd, "profile", 7) || !strncmp(cmd, "history", 7)) {
        static char out[3800];
        debug_stop_command(DEBUG_GDB, cmd, out, sizeof(out) - 2);
        size_t n = strlen(out);
        if (n && out[n - 1] != '\n')
            strcat(out, "\n");
        say_long(out);
    } else {
        say_long("monitor commands: reset, reset run (reset and run), reset halt or reset init (reset and halt "
            "at the boot ROM's first instruction); break <address> [if <condition>] [log [message]], "
            "watch <variable or address> [length] [write|read|access] [changes|=value], on sd-write|sd-read "
            "[first [last]], on net-connect [host][:port], on fault, on stack-overflow [lowest address], on "
            "null-pointer, each with any of log, halt, once, disabled, after <hits> and core 0|1; clear "
            "<address>|all, unwatch <address>|all, "
            "off <kind>|all, remove <n>, enable|disable <n>|all, stops, events [file]; symbols [ELF file] "
            "for the names these commands use; print <message>, with values in braces as a log message has "
            "them; backtrace [core], the calls as the simulator finds them; profile start [calls] [every "
            "<microseconds>], profile stop, profile clear, profile [functions], profile write <file>, "
            "profile folded <file>; history on, history off, history clear, history [instructions] [core "
            "0|1], the instructions each core ran last, with write <file> or full <file> after it to "
            "write them to a file\n");
    }
    reply("OK");
}

// The binary encoding escapes '#', '$', '}' and '*' with '}' and the byte XORed with 0x20.
static size_t unescape(const char *in, size_t len, uint8_t *out)
{
    size_t n = 0;
    for (size_t i = 0; i < len; i++)
        out[n++] = in[i] == '}' && i + 1 < len ? (uint8_t)(in[++i] ^ 0x20) : (uint8_t)in[i];
    return n;
}

static void resume(bool step, int core)
{
    if (step) {
        if (!debug_step(core))
            reply("E01");
        else
            stop_reply();
        return;
    }
    debug_resume();
    srv.running = true;
}

// vCont;ACTION[:THREAD][;ACTION...]: a step for any thread steps it alone, with the other core
// left halted, as a probe steps one core of the pair.
static void vcont(const char *p)
{
    int step_core = -1;
    while (*p == ';') {
        p++;
        char action = *p++;
        if (action == 'C' || action == 'S') {
            while (hex_digit(*p) >= 0)
                p++;
            action = (char)(action + ('a' - 'A'));
        }
        int core = srv.thread - 1;
        if (*p == ':') {
            p++;
            char thread[16] = {0};
            size_t n = 0;
            while (*p && *p != ';' && n < sizeof(thread) - 1)
                thread[n++] = *p++;
            core = core_of(thread);
        }
        if (action == 's' && step_core < 0)
            step_core = core < 0 ? 0 : core;
        while (*p && *p != ';')
            p++;
    }
    resume(step_core >= 0, step_core);
}

static void detach(const char *why)
{
    if (!srv.attached)
        return;
    debug_attach(DEBUG_GDB, false);
    srv.attached = srv.running = false;
    picocalc_sim_log("gdb: %s %s", srv.client, why);
}

// What follows prefix in s, or NULL if s does not start with it.
static const char *after(const char *s, const char *prefix)
{
    size_t n = strlen(prefix);
    return strncmp(s, prefix, n) ? NULL : s + n;
}

static void packet(char *body, size_t len)
{
    static uint8_t data[PACKET_SIZE];
    static char out[2 * PACKET_SIZE + 2];
    const char *p = body + 1;
    switch (body[0]) {
    case '?':
        if (!debug_halted(NULL)) {
            debug_request_halt();
            wait_halted();
        }
        srv.running = false;
        stop_reply();
        return;
    case 'g': read_registers(); return;
    case 'G': {
        size_t n;
        const reg_t *regs = target_regs(&n);
        for (size_t i = 0; i < n && *p; i++)
            p = set_reg(p, &regs[i], srv.thread - 1);
        reply("OK");
        return;
    }
    case 'p': {
        size_t n;
        const reg_t *regs = target_regs(&n);
        uint32_t r = parse_hex(&p);
        if (r >= n) {
            reply("E01");
            return;
        }
        put_reg(out, &regs[r], srv.thread - 1);
        reply(out);
        return;
    }
    case 'P': {
        size_t n;
        const reg_t *regs = target_regs(&n);
        uint32_t r = parse_hex(&p);
        if (r >= n || *p != '=') {
            reply("E01");
            return;
        }
        set_reg(p + 1, &regs[r], srv.thread - 1);
        reply("OK");
        return;
    }
    case 'm': {
        uint32_t addr = parse_hex(&p);
        p++;
        uint32_t n = parse_hex(&p);
        if (n > PACKET_SIZE / 2 - 8)
            n = PACKET_SIZE / 2 - 8;
        size_t got = debug_read_mem(srv.thread - 1, addr, data, n);
        if (!got) {
            reply("E01");
            return;
        }
        hex_encode(out, data, got);
        reply(out);
        return;
    }
    case 'M':
    case 'X': {
        uint32_t addr = parse_hex(&p);
        p++;
        uint32_t n = parse_hex(&p);
        const char *colon = strchr(p, ':');
        if (!colon || n > sizeof(data)) {
            reply("E01");
            return;
        }
        size_t got = body[0] == 'M' ? hex_decode(colon + 1, data, n)
                                    : unescape(colon + 1, len - (size_t)(colon + 1 - body), data);
        reply(got >= n && debug_write_mem(srv.thread - 1, addr, data, n) ? "OK" : "E01");
        return;
    }
    case 'c':
    case 'C': resume(false, 0); return;
    case 's':
    case 'S': resume(true, srv.thread - 1); return;
    case 'H':
        if (body[1] == 'g' || body[1] == 'c') {
            int core = core_of(body + 2);
            if (core >= 0)
                srv.thread = core + 1;
        }
        reply("OK");
        return;
    case 'T': reply(core_of(p) >= 0 ? "OK" : "E01"); return;
    case 'Z':
    case 'z':
        // Software and hardware breakpoints alike, then write, read and access watchpoints, which
        // stop after the instruction making the access, as the chip's DWT does.
        if (body[1] == '0' || body[1] == '1') {
            p = body + 3;
            uint32_t addr = parse_hex(&p);
            reply(debug_breakpoint(DEBUG_GDB, addr, body[0] == 'Z') ? "OK" : "E01");
        } else if (body[1] >= '2' && body[1] <= '4' && body[2] == ',') {
            p = body + 3;
            uint32_t addr = parse_hex(&p);
            uint32_t len = *p == ',' ? (p++, parse_hex(&p)) : 0;
            int access = body[1] == '2' ? 1 : body[1] == '3' ? 2 : 3;
            reply(debug_gdb_watch(body[0] == 'Z', addr, len, access) ? "OK" : "E01");
        } else {
            reply("");
        }
        return;
    case 'D':
        reply("OK");
        detach("detached");
        return;
    case 'k': detach("killed the session"); return;
    default: break;
    }

    if (after(body, "qSupported")) {
        reply("PacketSize=4000;qXfer:features:read+;qXfer:memory-map:read+;QStartNoAckMode+;vContSupported+");
    } else if (!strcmp(body, "QStartNoAckMode")) {
        reply("OK");
        srv.no_ack = true;
    } else if ((p = after(body, "qXfer:features:read:target.xml:"))) {
        static char doc[8192];
        target_xml(doc, sizeof(doc));
        xfer(doc, p);
    } else if ((p = after(body, "qXfer:memory-map:read::"))) {
        static char doc[2048];
        memory_map_xml(doc, sizeof(doc));
        xfer(doc, p);
    } else if (!strcmp(body, "qAttached")) {
        reply("1");
    } else if (!strcmp(body, "qC")) {
        snprintf(out, sizeof(out), "QC%x", srv.thread);
        reply(out);
    } else if (!strcmp(body, "qfThreadInfo")) {
        reply("m1,2");
    } else if (!strcmp(body, "qsThreadInfo")) {
        reply("l");
    } else if ((p = after(body, "qThreadExtraInfo,"))) {
        char state[160];
        int core = core_of(p);
        debug_core_state(core, state, sizeof(state));
        hex_encode(out, (const uint8_t *)state, strlen(state));
        reply(out);
    } else if ((p = after(body, "qRcmd,"))) {
        monitor(p);
    } else if (after(body, "qSymbol")) {
        reply("OK");
    } else if (!strcmp(body, "vCont?")) {
        reply("vCont;c;C;s;S");
    } else if ((p = after(body, "vCont"))) {
        vcont(p);
    } else if ((p = after(body, "vFlashErase:"))) {
        uint32_t addr = parse_hex(&p);
        p++;
        reply(debug_flash_erase(addr, parse_hex(&p)) ? "OK" : "E01");
    } else if ((p = after(body, "vFlashWrite:"))) {
        uint32_t addr = parse_hex(&p);
        p++;
        size_t n = unescape(p, len - (size_t)(p - body), data);
        reply(debug_flash_write(addr, data, n) ? "OK" : "E01");
    } else if (!strcmp(body, "vFlashDone")) {
        debug_flash_done();
        reply("OK");
    } else if (after(body, "vKill")) {
        reply("OK");
        detach("killed the session");
    } else {
        reply("");
    }
}

static void drop_client(const char *why)
{
    if (srv.fd == SOCK_NONE)
        return;
    detach(why);
    sock_close(srv.fd);
    srv.fd = SOCK_NONE;
}

static void take_client(void)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    sock_t fd = accept(srv.listen_fd, (struct sockaddr *)&sa, &sl);
    if (fd == SOCK_NONE)
        return;
    char who[64];
    snprintf(who, sizeof(who), "%s:%u", inet_ntoa(sa.sin_addr), ntohs(sa.sin_port));
    // A probe has one debugger behind it.
    if (srv.fd != SOCK_NONE) {
        picocalc_sim_log("gdb: refused %s, as %s is connected", who, srv.client);
        sock_close(fd);
        return;
    }
    sock_set_nonblock(fd);
    sock_setopt(fd, IPPROTO_TCP, TCP_NODELAY, 1);
    srv.fd = fd;
    srv.no_ack = srv.running = false;
    srv.attached = true;
    srv.in_len = 0;
    srv.thread = 1;
    snprintf(srv.client, sizeof(srv.client), "%s", who);
    debug_attach(DEBUG_GDB, true);
    picocalc_sim_log("gdb: %s connected", who);
}

// Takes the packets that have arrived whole, with their checksums checked as far as acknowledging
// them goes: TCP has already made sure of the bytes.
static void receive(void)
{
    ssize_t n = sock_recv(srv.fd, srv.in + srv.in_len, sizeof(srv.in) - 1 - srv.in_len);
    if (n == 0 || (n < 0 && !sock_again(sock_errno()))) {
        drop_client("disconnected");
        return;
    }
    if (n < 0)
        return;
    srv.in_len += (size_t)n;
    size_t at = 0;
    while (at < srv.in_len && srv.fd != SOCK_NONE) {
        char ch = srv.in[at];
        if (ch == 0x03) {
            if (srv.running)
                debug_request_halt();
            at++;
            continue;
        }
        if (ch == '-') {
            send_raw(srv.last, strlen(srv.last));
            at++;
            continue;
        }
        if (ch != '$') {
            at++;
            continue;
        }
        char *hash = memchr(srv.in + at, '#', srv.in_len - at);
        if (!hash || (size_t)(hash - srv.in) + 3 > srv.in_len)
            break;
        size_t len = (size_t)(hash - (srv.in + at + 1));
        char *body = srv.in + at + 1;
        at = (size_t)(hash - srv.in) + 3;
        *hash = 0;
        if (!srv.no_ack)
            send_raw("+", 1);
        packet(body, len);
    }
    if (at >= srv.in_len)
        srv.in_len = 0;
    else if (at) {
        memmove(srv.in, srv.in + at, srv.in_len - at);
        srv.in_len -= at;
    }
    // A packet too long for the buffer is dropped, as GDB was told how long one may be.
    if (srv.in_len == sizeof(srv.in) - 1)
        srv.in_len = 0;
}

static void *run(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;) {
        if (srv.listen_fd == SOCK_NONE) {
            pthread_cond_wait(&opened, &lock);
            continue;
        }
        struct pollfd fds[2];
        size_t n = 0;
        fds[n++] = (struct pollfd){.fd = srv.listen_fd, .events = POLLIN};
        if (srv.fd != SOCK_NONE)
            fds[n++] = (struct pollfd){.fd = srv.fd, .events = POLLIN};
        pthread_mutex_unlock(&lock);
        sock_poll(fds, n, POLL_MS);
        pthread_mutex_lock(&lock);
        if (srv.listen_fd == SOCK_NONE || fds[0].fd != srv.listen_fd)
            continue;
        if (fds[0].revents)
            take_client();
        if (n > 1 && srv.fd == fds[1].fd && fds[1].revents)
            receive();
        if (srv.running && srv.fd != SOCK_NONE && debug_halted(NULL)) {
            srv.running = false;
            stop_reply();
        }
    }
    return NULL;
}

bool picocalc_sim_gdb_open(const char *spec, char *why, size_t whylen)
{
    uint32_t ip = 0;
    uint16_t port = 0;
    bool off = !spec || !*spec;
    if (!off && !picocalc_sim_uart_tcp_parse(spec, &ip, &port)) {
        snprintf(why, whylen, "%s is not [ADDR:]PORT with an IPv4 ADDR or *", spec);
        return false;
    }

    // The old server goes first, so that the new one can have the same port.
    pthread_mutex_lock(&lock);
    drop_client("disconnected, as the GDB server changed");
    if (srv.listen_fd != SOCK_NONE)
        sock_close(srv.listen_fd);
    srv.listen_fd = SOCK_NONE;
    srv.where[0] = srv.error[0] = 0;
    pthread_mutex_unlock(&lock);
    if (off)
        return true;

    sock_startup();
    sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
#ifndef _WIN32
    if (fd != SOCK_NONE)
        sock_setopt(fd, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(ip)};
    bool ok = fd != SOCK_NONE && bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(fd, 2) == 0 &&
              sock_set_nonblock(fd);
    int err = sock_errno();

    pthread_mutex_lock(&lock);
    if (!ok) {
        snprintf(srv.error, sizeof(srv.error), "cannot listen on port %u: %s", port, sock_strerror(err));
        snprintf(why, whylen, "%s", srv.error);
        if (fd != SOCK_NONE)
            sock_close(fd);
        picocalc_sim_log("gdb: %s", srv.error);
    } else {
        srv.listen_fd = fd;
        snprintf(srv.where, sizeof(srv.where), "%s:%u", ip == INADDR_ANY ? "*" : inet_ntoa(sa.sin_addr), port);
        picocalc_sim_log("gdb: GDB server on %s", srv.where);
        if (!thread_started) {
            pthread_t t;
            thread_started = pthread_create(&t, NULL, run, NULL) == 0;
            if (thread_started)
                pthread_detach(t);
        }
        pthread_cond_signal(&opened);
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

void picocalc_sim_gdb_status(char *text, size_t len)
{
    text[0] = 0;
    pthread_mutex_lock(&lock);
    if (srv.fd != SOCK_NONE)
        snprintf(text, len, "On %s, with %s connected", srv.where, srv.client);
    else if (srv.listen_fd != SOCK_NONE)
        snprintf(text, len, "On %s, waiting for GDB", srv.where);
    else if (srv.error[0])
        snprintf(text, len, "Off: %s", srv.error);
    pthread_mutex_unlock(&lock);
}
