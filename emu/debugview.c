// The Debugger window's look into the machine: registers, disassembly, memory, and a view of each
// peripheral built from the chip's own state, so that reading it changes nothing.
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chip.h"
#include "debug.h"
#include "disasm.h"
#include "elf.h"
#include "expr.h"
#include "picocalc-sim/debugger.h"
#include "picocalc-sim/sim.h"
#include "unwind.h"

#define PAD_PDE (1u << 2)
#define PAD_PUE (1u << 3)
#define PAD_IE (1u << 6)
#define PAD_OD (1u << 7)
#define PAD_ISO (1u << 8)

static bool peek16(chip_t *m, int core, uint32_t addr, uint16_t *v)
{
    bool ok = true;
    *v = (uint16_t)peek_read(&m->core[core], addr, 2, &ok);
    return ok;
}

static bool peek32(chip_t *m, int core, uint32_t addr, uint32_t *v)
{
    bool ok = true;
    *v = peek_read(&m->core[core], addr, 4, &ok);
    return ok;
}

static bool valid_core(int core)
{
    return core == 0 || core == 1;
}

// ---------------------------------------------------------------------------------------------
// Control

static const char *halt_reason(chip_t *m, int core)
{
    uint32_t pc = m->core[core].r[15];
    uint16_t hw;
    if (peek16(m, core, pc, &hw) && (hw & 0xff00) == 0xbe00)
        return "BKPT";
    uint32_t bps[DEBUG_MAX_BREAKPOINTS];
    for (int client = DEBUG_GDB; client <= DEBUG_STOPS; client++) {
        int n = debug_breakpoints(client, bps, DEBUG_MAX_BREAKPOINTS);
        for (int i = 0; i < n && i < DEBUG_MAX_BREAKPOINTS; i++)
            if (bps[i] == pc)
                return "breakpoint";
    }
    return NULL;
}

void picocalc_sim_dbg_status(picocalc_sim_dbg_status_t *s)
{
    memset(s, 0, sizeof(*s));
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    s->ready = m != NULL;
    s->attached = debug_attached(DEBUG_WINDOW);
    s->gdb = debug_attached(DEBUG_GDB);
    s->halted = debug_halted(&s->stop_core) != 0;
    for (int i = 0; m && i < 2; i++) {
        const cpu_t *c = &m->core[i];
        char at[96];
        snprintf(s->core[i], sizeof(s->core[i]), "%s at %08x%s", cpu_state_name(c), c->r[15],
                 elf_symbol_note(debug_symbols(), c->r[15], at, sizeof(at)));
    }
    if (m) {
        s->rp2040 = m->rp2040;
        const char *stop = debug_stop_reason();
        if (s->halted && stop)
            snprintf(s->stop, sizeof(s->stop), "%s", stop);
        else if (s->halted)
            s->why = halt_reason(m, s->stop_core);
    }
    picocalc_sim_machine_unlock();
}

void picocalc_sim_dbg_halt(void)
{
    debug_attach(DEBUG_WINDOW, true);
    debug_request_halt();
}

void picocalc_sim_dbg_run(void)
{
    debug_resume();
}

bool picocalc_sim_dbg_step(int core)
{
    debug_attach(DEBUG_WINDOW, true);
    return debug_step(core);
}

bool picocalc_sim_dbg_step_over(int core)
{
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    bool ok = m && valid_core(core) && debug_halted(NULL);
    bool call = false;
    uint32_t next = 0;
    if (ok) {
        uint32_t pc = m->core[core].r[15];
        uint16_t hw1 = 0, hw2 = 0;
        peek16(m, core, pc, &hw1);
        bool wide = disasm_is_32bit(hw1);
        if (wide)
            peek16(m, core, pc + 2, &hw2);
        // BL, and BLX through a register.
        call = (wide && (hw1 & 0xf800) == 0xf000 && (hw2 & 0xd000) == 0xd000) || (!wide && (hw1 & 0xff87) == 0x4780);
        next = pc + (wide ? 4 : 2);
    }
    if (ok && call) {
        debug_attach(DEBUG_WINDOW, true);
        debug_step_from(core, m->core[core].r[13]);
        ok = debug_breakpoint(DEBUG_STEP_OVER, next, true);
        if (ok)
            debug_resume();
    }
    picocalc_sim_machine_unlock();
    return ok && (call || picocalc_sim_dbg_step(core));
}

bool picocalc_sim_dbg_step_out(int core)
{
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    unwind_frame_t f[2];
    bool ok = m && valid_core(core) && debug_halted(NULL) && unwind_calls(m, core, f, 2) == 2;
    if (ok) {
        debug_attach(DEBUG_WINDOW, true);
        debug_step_from(core, f[1].sp);
        ok = debug_breakpoint(DEBUG_STEP_OVER, f[1].pc, true);
        if (ok)
            debug_resume();
    }
    picocalc_sim_machine_unlock();
    return ok;
}

int picocalc_sim_dbg_calls(int core, picocalc_sim_dbg_frame_t *out, int max)
{
    static unwind_frame_t f[256];
    if (max > 256)
        max = 256;
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    int n = m && valid_core(core) ? unwind_calls(m, core, f, max) : 0;
    for (int i = 0; i < n; i++) {
        out[i] = (picocalc_sim_dbg_frame_t){.pc = f[i].pc, .sp = f[i].sp, .exception = f[i].exception,
                                            .how = "rcpes"[f[i].how]};
        if (f[i].exception)
            unwind_exception_name(f[i].exception, out[i].handler, sizeof(out[i].handler));
        char note[128];
        elf_symbol_note(m->symbols, f[i].pc, note, sizeof(note));
        // The note comes as " (name+0x12)".
        if (note[0])
            snprintf(out[i].where, sizeof(out[i].where), "%.*s", (int)strlen(note) - 3, note + 2);
    }
    picocalc_sim_machine_unlock();
    return n;
}

const char *picocalc_sim_dbg_frame_text(int n, const picocalc_sim_dbg_frame_t *f, const picocalc_sim_dbg_frame_t *prev,
                                        char *buf, size_t len)
{
    int at = snprintf(buf, len, "#%-2d %08x%s%s", n, f->pc, f->where[0] ? "  " : "", f->where);
    if (at < 0 || (size_t)at >= len)
        return buf;
    if (f->how == 'e' && prev)
        snprintf(buf + at, len - (size_t)at, "  (where %s interrupted it)", prev->handler);
    else if (f->how == 's')
        snprintf(buf + at, len - (size_t)at, "  (a return address found on the stack)");
    return buf;
}

bool picocalc_sim_dbg_run_to(uint32_t addr)
{
    debug_attach(DEBUG_WINDOW, true);
    debug_step_from(-1, 0);
    bool ok = debug_breakpoint(DEBUG_STEP_OVER, addr, true);
    if (ok)
        debug_resume();
    return ok;
}

void picocalc_sim_dbg_detach(void)
{
    debug_attach(DEBUG_WINDOW, false);
}

// ---------------------------------------------------------------------------------------------
// Registers

static const char *const fp_names[32] = {
    "s0",  "s1",  "s2",  "s3",  "s4",  "s5",  "s6",  "s7",  "s8",  "s9",  "s10", "s11", "s12", "s13", "s14", "s15",
    "s16", "s17", "s18", "s19", "s20", "s21", "s22", "s23", "s24", "s25", "s26", "s27", "s28", "s29", "s30", "s31",
};

static const struct {
    const char *name;
    int id;
    bool v8;
} core_regs[] = {
    {"r0", 0, false},
    {"r1", 1, false},
    {"r2", 2, false},
    {"r3", 3, false},
    {"r4", 4, false},
    {"r5", 5, false},
    {"r6", 6, false},
    {"r7", 7, false},
    {"r8", 8, false},
    {"r9", 9, false},
    {"r10", 10, false},
    {"r11", 11, false},
    {"r12", 12, false},
    {"sp", CPU_DREG_SP, false},
    {"lr", CPU_DREG_LR, false},
    {"pc", CPU_DREG_PC, false},
    {"xpsr", CPU_DREG_XPSR, false},
    {"msp", CPU_DREG_MSP, false},
    {"psp", CPU_DREG_PSP, false},
    {"primask", CPU_DREG_PRIMASK, false},
    {"basepri", CPU_DREG_BASEPRI, true},
    {"faultmask", CPU_DREG_FAULTMASK, true},
    {"control", CPU_DREG_CONTROL, false},
    {"msp_ns", CPU_DREG_MSP_NS, true},
    {"psp_ns", CPU_DREG_PSP_NS, true},
    {"msp_s", CPU_DREG_MSP_S, true},
    {"psp_s", CPU_DREG_PSP_S, true},
};

bool debug_register_id(const char *name, int *id)
{
    for (size_t i = 0; i < sizeof(core_regs) / sizeof(core_regs[0]); i++)
        if (!strcmp(name, core_regs[i].name)) {
            *id = core_regs[i].id;
            return true;
        }
    for (int i = 0; i < 32; i++)
        if (!strcmp(name, fp_names[i])) {
            *id = CPU_DREG_S0 + i;
            return true;
        }
    if (!strcmp(name, "fpscr")) {
        *id = CPU_DREG_FPSCR;
        return true;
    }
    return false;
}

int picocalc_sim_dbg_registers(int core, picocalc_sim_dbg_reg_t *regs, int max)
{
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    int n = 0;
    if (m && valid_core(core)) {
        cpu_t *c = &m->core[core];
        for (size_t i = 0; i < sizeof(core_regs) / sizeof(core_regs[0]); i++) {
            if (core_regs[i].v8 && !c->v8)
                continue;
            if (n < max)
                regs[n] = (picocalc_sim_dbg_reg_t){core_regs[i].name, core_regs[i].id,
                                                   cpu_debug_read(c, core_regs[i].id), false};
            n++;
        }
        if (c->v8) {
            if (n < max)
                regs[n] = (picocalc_sim_dbg_reg_t){"fpscr", CPU_DREG_FPSCR, cpu_debug_read(c, CPU_DREG_FPSCR), true};
            n++;
            for (int i = 0; i < 32; i++, n++)
                if (n < max)
                    regs[n] = (picocalc_sim_dbg_reg_t){fp_names[i], CPU_DREG_S0 + i,
                                                       cpu_debug_read(c, CPU_DREG_S0 + i), true};
        }
    }
    picocalc_sim_machine_unlock();
    return n;
}

bool picocalc_sim_dbg_write_register(int core, int id, uint32_t value)
{
    return debug_write_reg(core, id, value);
}

// ---------------------------------------------------------------------------------------------
// Code and memory

bool picocalc_sim_dbg_load_symbols(const char *path, char *out, size_t len)
{
    return debug_load_symbols(path, out, len);
}

size_t picocalc_sim_dbg_symbols_file(char *path, size_t len, size_t *variables)
{
    return debug_symbols_file(path, len, variables);
}

void picocalc_sim_dbg_firmware(char *path, size_t len, char *why, size_t why_len)
{
    debug_firmware_file(path, len, why, why_len);
}

const char *picocalc_sim_dbg_symbol(uint32_t addr, char *buf, size_t len)
{
    picocalc_sim_machine_lock();
    uint32_t off = 0;
    const char *name = elf_symbol_at(debug_symbols(), addr, &off);
    if (!name)
        snprintf(buf, len, "%s", "");
    else if (off)
        snprintf(buf, len, "%s+0x%x", name, off);
    else
        snprintf(buf, len, "%s", name);
    picocalc_sim_machine_unlock();
    return buf;
}

// Whether the instruction is LDR (literal), the one that loads the whole word it notes.
static bool word_literal(uint16_t hw1, bool wide)
{
    return wide ? (hw1 & 0xff7f) == 0xf85f : (hw1 & 0xf800) == 0x4800;
}

int picocalc_sim_dbg_disassemble(int core, uint32_t addr, int count, picocalc_sim_dbg_insn_t *out)
{
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    if (!m || !valid_core(core)) {
        picocalc_sim_machine_unlock();
        return 0;
    }
    const elf_symbols_t *syms = debug_symbols();
    unsigned flags = m->rp2040 ? DISASM_V6M : 0;
    uint8_t it = 0;
    addr &= ~1u;
    for (int i = 0; i < count; i++) {
        picocalc_sim_dbg_insn_t *o = &out[i];
        memset(o, 0, sizeof(*o));
        o->addr = addr;
        uint32_t off = 0;
        const char *label = elf_symbol_at(syms, addr, &off);
        if (label && !off)
            snprintf(o->label, sizeof(o->label), "%s", label);
        uint16_t hw1 = 0, hw2 = 0;
        o->readable = peek16(m, core, addr, &hw1);
        bool wide = o->readable && disasm_is_32bit(hw1);
        if (wide)
            o->readable = peek16(m, core, addr + 2, &hw2);
        if (!o->readable) {
            o->len = 2;
            it = 0;
            snprintf(o->text, sizeof(o->text), "%s", "??");
            addr += 2;
            continue;
        }
        disasm_insn_t in;
        o->len = disasm_thumb(addr, hw1, hw2, flags, &it, &in);
        o->hw[0] = hw1;
        o->hw[1] = hw2;
        if (in.undefined) {
            snprintf(o->text, sizeof(o->text), "%s", "<undefined>");
        } else {
            snprintf(o->text, sizeof(o->text), "%s", in.text);
            const char *to = (in.kind == DISASM_BRANCH || in.kind == DISASM_CALL) ? elf_symbol_at(syms, in.target, &off)
                                                                                 : NULL;
            size_t used = strlen(o->text);
            if (to && off)
                snprintf(o->text + used, sizeof(o->text) - used, " <%s+0x%x>", to, off);
            else if (to)
                snprintf(o->text + used, sizeof(o->text) - used, " <%s>", to);
        }
        snprintf(o->comment, sizeof(o->comment), "%s", in.comment);
        uint32_t word;
        if (!in.undefined && in.kind == DISASM_LITERAL && word_literal(hw1, wide) &&
            peek32(m, core, in.target, &word)) {
            size_t used = strlen(o->comment);
            const char *sym = elf_symbol_at(syms, word, &off);
            if (sym && off)
                snprintf(o->comment + used, sizeof(o->comment) - used, " = 0x%08x <%s+0x%x>", word, sym, off);
            else if (sym)
                snprintf(o->comment + used, sizeof(o->comment) - used, " = 0x%08x <%s>", word, sym);
            else
                snprintf(o->comment + used, sizeof(o->comment) - used, " = 0x%08x", word);
        }
        addr += o->len;
    }
    picocalc_sim_machine_unlock();
    return count;
}

// Steps through instruction lengths from start; returns where the one `before` ahead of addr
// starts, or 0 if decoding from start does not land on addr.
static uint32_t line_up(chip_t *m, int core, uint32_t start, uint32_t addr, int before)
{
    uint32_t ring[64];
    int n = 0;
    for (uint32_t a = start; a < addr;) {
        ring[n++ % 64] = a;
        uint16_t hw;
        a += peek16(m, core, a, &hw) && disasm_is_32bit(hw) ? 4 : 2;
        if (a > addr)
            return 0;
    }
    if (n < before)
        return n ? ring[0] : addr;
    return ring[(n - before) % 64];
}

uint32_t picocalc_sim_dbg_back(int core, uint32_t addr, int before)
{
    addr &= ~1u;
    if (before > 60)
        before = 60;
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    uint32_t start = addr;
    if (m && valid_core(core) && before > 0) {
        start = 0;
        // The function addr is in starts on an instruction, which settles how its code lines up.
        uint32_t off = 0;
        if (elf_symbol_at(debug_symbols(), addr, &off) && off && off <= (uint32_t)before * 4 + 64)
            start = line_up(m, core, addr - off, addr, before);
        for (uint32_t span = (uint32_t)before * 4; !start && span >= (uint32_t)before * 2; span -= 2)
            if (span <= addr)
                start = line_up(m, core, addr - span, addr, before);
        if (!start)
            start = addr - (uint32_t)before * 2;
    }
    picocalc_sim_machine_unlock();
    return start;
}

void picocalc_sim_dbg_peek(int core, uint32_t addr, uint8_t *buf, bool *valid, size_t len)
{
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    for (size_t i = 0; i < len;) {
        // Peripheral registers are read whole, as the bus only takes them a word at a time.
        uint32_t word = (addr + (uint32_t)i) & ~3u, v = 0;
        bool ok = m && valid_core(core) && peek32(m, core, word, &v);
        for (; i < len && ((addr + (uint32_t)i) & ~3u) == word; i++) {
            buf[i] = ok ? (uint8_t)(v >> (8 * ((addr + (uint32_t)i) & 3))) : 0;
            valid[i] = ok;
        }
    }
    picocalc_sim_machine_unlock();
}

bool picocalc_sim_dbg_poke(int core, uint32_t addr, const uint8_t *buf, size_t len)
{
    return debug_write_mem(core, addr, buf, len);
}

bool picocalc_sim_dbg_eval(int core, const char *text, bool address, uint32_t *value, char *err, size_t errlen)
{
    expr_t e;
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    cpu_t *c = m && valid_core(core) ? &m->core[core] : NULL;
    bool ok = expr_parse(text, address, &e, err, errlen);
    if (ok && !(ok = expr_eval(&e, c, value)))
        snprintf(err, errlen, "\"%.60s\" cannot be worked out: %s.", text,
                 c ? "it reads memory that cannot be read, or divides by zero" : "no machine is running");
    picocalc_sim_machine_unlock();
    return ok;
}

bool picocalc_sim_dbg_format(int core, const char *text, char fmt, uint32_t *value, char *out, size_t len)
{
    picocalc_sim_machine_lock();
    bool ok = picocalc_sim_dbg_eval(core, text, false, value, out, len);
    if (ok)
        expr_format(&debug_chip()->core[core], *value, fmt, out, len);
    picocalc_sim_machine_unlock();
    return ok;
}

bool picocalc_sim_dbg_place(int core, const char *text, bool *reg, uint32_t *addr, int *size, char *err,
                            size_t errlen)
{
    expr_t e;
    expr_place_t p;
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    cpu_t *c = m && valid_core(core) ? &m->core[core] : NULL;
    bool ok = c != NULL;
    if (!ok)
        snprintf(err, errlen, "No machine is running.");
    if (ok && (ok = expr_parse(text, false, &e, err, errlen)) && !(ok = expr_place(&e, c, &p)))
        snprintf(err, errlen, "\"%.60s\" is a value worked out from others, held in no register or memory.", text);
    if (ok) {
        *reg = p.reg;
        *addr = p.addr;
        *size = p.size;
    }
    picocalc_sim_machine_unlock();
    return ok;
}

bool picocalc_sim_dbg_address(int core, const char *expr, uint32_t *addr)
{
    char err[160];
    return picocalc_sim_dbg_eval(core, expr, true, addr, err, sizeof(err));
}

bool picocalc_sim_dbg_assign(int core, const char *place, const char *value, char *err, size_t errlen)
{
    expr_t pe, ve;
    expr_place_t p;
    uint32_t v;
    err[0] = 0;
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    cpu_t *c = m && valid_core(core) ? &m->core[core] : NULL;
    bool ok = c != NULL;
    if (!ok)
        snprintf(err, errlen, "No machine is running.");
    if (ok && (ok = expr_parse(place, false, &pe, err, errlen)) && !(ok = expr_place(&pe, c, &p)))
        snprintf(err, errlen,
                 "\"%.60s\" is not a register, a variable of 1, 2 or 4 bytes, or memory such as *p or byte(x).",
                 place);
    if (ok && (ok = expr_parse(value, false, &ve, err, errlen)) && !(ok = expr_eval(&ve, c, &v)))
        snprintf(err, errlen, "\"%.60s\" cannot be worked out.", value);
    if (ok && p.reg) {
        ok = debug_write_reg(core, p.id, v);
    } else if (ok) {
        uint8_t bytes[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
        ok = debug_write_mem(core, p.addr, bytes, (size_t)p.size);
    }
    if (!ok && !err[0])
        snprintf(err, errlen, "\"%.60s\" cannot be written.", place);
    picocalc_sim_machine_unlock();
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Peripheral views

typedef struct {
    picocalc_sim_dbg_row_t *rows;
    int n, max;
} rows_t;

static picocalc_sim_dbg_row_t *last(rows_t *r)
{
    return r->n > 0 && r->n <= r->max ? &r->rows[r->n - 1] : NULL;
}

static void __attribute__((format(PICOCALC_SIM_PRINTF_FORMAT, 4, 5)))
row(rows_t *r, int depth, const char *name, const char *fmt, ...)
{
    r->n++;
    picocalc_sim_dbg_row_t *o = last(r);
    if (!o)
        return;
    memset(o, 0, sizeof(*o));
    o->depth = (uint8_t)depth;
    snprintf(o->name, sizeof(o->name), "%s", name);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(o->value, sizeof(o->value), fmt, ap);
    va_end(ap);
}

// Adds to the last row's note, after a comma if it has one already.
static void __attribute__((format(PICOCALC_SIM_PRINTF_FORMAT, 2, 3))) note(rows_t *r, const char *fmt, ...)
{
    picocalc_sim_dbg_row_t *o = last(r);
    if (!o)
        return;
    size_t used = strlen(o->note);
    if (used && used + 2 < sizeof(o->note)) {
        memcpy(o->note + used, ", ", 3);
        used += 2;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(o->note + used, sizeof(o->note) - used, fmt, ap);
    va_end(ap);
}

// Adds to the last row's value, for values that are lists.
static void __attribute__((format(PICOCALC_SIM_PRINTF_FORMAT, 2, 3))) item(rows_t *r, const char *fmt, ...)
{
    picocalc_sim_dbg_row_t *o = last(r);
    if (!o)
        return;
    size_t used = strlen(o->value);
    if (used && used + 2 < sizeof(o->value)) {
        memcpy(o->value + used, ", ", 3);
        used += 2;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(o->value + used, sizeof(o->value) - used, fmt, ap);
    va_end(ap);
}

static void none_if_empty(rows_t *r)
{
    picocalc_sim_dbg_row_t *o = last(r);
    if (o && !o->value[0])
        snprintf(o->value, sizeof(o->value), "none");
}

static void flag(rows_t *r, bool on, const char *text)
{
    if (on)
        note(r, "%s", text);
}

// The names of the bits set in v, from bit 0 up.
static void bits(rows_t *r, uint32_t v, const char *const *names, int count)
{
    for (int i = 0; i < count; i++)
        if (((v >> i) & 1) && names[i] && *names[i])
            note(r, "%s", names[i]);
}

static const char *hz(uint64_t f, char *buf, size_t len)
{
    if (f >= 1000000)
        snprintf(buf, len, "%.6g MHz", (double)f / 1e6);
    else if (f >= 1000)
        snprintf(buf, len, "%.6g kHz", (double)f / 1e3);
    else
        snprintf(buf, len, "%llu Hz", (unsigned long long)f);
    return buf;
}

static void sym_note(rows_t *r, uint32_t addr)
{
    uint32_t off;
    const char *name = elf_symbol_at(debug_symbols(), addr, &off);
    if (name && off)
        note(r, "%s+0x%x", name, off);
    else if (name)
        note(r, "%s", name);
}

static const char *const rp2350_resets[] = {
    "ADC",      "BUSCTRL", "DMA",     "HSTX",   "I2C0",   "I2C1",    "IO_BANK0", "IO_QSPI", "JTAG",   "PADS_BANK0",
    "PADS_QSPI", "PIO0",   "PIO1",    "PIO2",   "PLL_SYS", "PLL_USB", "PWM",     "SHA256",  "SPI0",   "SPI1",
    "SYSCFG",   "SYSINFO", "TBMAN",   "TIMER0", "TIMER1", "TRNG",    "UART0",    "UART1",   "USBCTRL",
};
static const char *const rp2040_resets[] = {
    "ADC",       "BUSCTRL", "DMA",     "I2C0",  "I2C1",   "IO_BANK0", "IO_QSPI", "JTAG",  "PADS_BANK0",
    "PADS_QSPI", "PIO0",    "PIO1",    "PLL_SYS", "PLL_USB", "PWM",   "RTC",     "SPI0",  "SPI1",
    "SYSCFG",    "SYSINFO", "TBMAN",   "TIMER", "UART0",  "UART1",    "USBCTRL",
};

static const char *const *reset_names(chip_t *m, int *count)
{
    *count = m->rp2040 ? (int)(sizeof(rp2040_resets) / sizeof(rp2040_resets[0]))
                       : (int)(sizeof(rp2350_resets) / sizeof(rp2350_resets[0]));
    return m->rp2040 ? rp2040_resets : rp2350_resets;
}

static uint32_t resets_reg(chip_t *m)
{
    return m->rp2040 ? m->rp.resets : m->resets;
}

static bool held_in_reset(chip_t *m, const char *block)
{
    int count;
    const char *const *names = reset_names(m, &count);
    for (int i = 0; i < count; i++)
        if (!strcmp(names[i], block))
            return (resets_reg(m) >> i) & 1;
    return false;
}

static const char *const rp2350_irqs[] = {
    "TIMER0_IRQ_0",   "TIMER0_IRQ_1",   "TIMER0_IRQ_2",     "TIMER0_IRQ_3",     "TIMER1_IRQ_0",   "TIMER1_IRQ_1",
    "TIMER1_IRQ_2",   "TIMER1_IRQ_3",   "PWM_IRQ_WRAP_0",   "PWM_IRQ_WRAP_1",   "DMA_IRQ_0",      "DMA_IRQ_1",
    "DMA_IRQ_2",      "DMA_IRQ_3",      "USBCTRL_IRQ",      "PIO0_IRQ_0",       "PIO0_IRQ_1",     "PIO1_IRQ_0",
    "PIO1_IRQ_1",     "PIO2_IRQ_0",     "PIO2_IRQ_1",       "IO_IRQ_BANK0",     "IO_IRQ_BANK0_NS", "IO_IRQ_QSPI",
    "IO_IRQ_QSPI_NS", "SIO_IRQ_FIFO",   "SIO_IRQ_BELL",     "SIO_IRQ_FIFO_NS",  "SIO_IRQ_BELL_NS", "SIO_IRQ_MTIMECMP",
    "CLOCKS_IRQ",     "SPI0_IRQ",       "SPI1_IRQ",         "UART0_IRQ",        "UART1_IRQ",      "ADC_IRQ_FIFO",
    "I2C0_IRQ",       "I2C1_IRQ",       "OTP_IRQ",          "TRNG_IRQ",         "PROC0_IRQ_CTI",  "PROC1_IRQ_CTI",
    "PLL_SYS_IRQ",    "PLL_USB_IRQ",    "POWMAN_IRQ_POW",   "POWMAN_IRQ_TIMER", "SPARE_IRQ_0",    "SPARE_IRQ_1",
    "SPARE_IRQ_2",    "SPARE_IRQ_3",    "SPARE_IRQ_4",      "SPARE_IRQ_5",
};
static const char *const rp2040_irqs[] = {
    "TIMER_IRQ_0",  "TIMER_IRQ_1", "TIMER_IRQ_2",  "TIMER_IRQ_3",   "PWM_IRQ_WRAP", "USBCTRL_IRQ", "XIP_IRQ",
    "PIO0_IRQ_0",   "PIO0_IRQ_1",  "PIO1_IRQ_0",   "PIO1_IRQ_1",    "DMA_IRQ_0",    "DMA_IRQ_1",   "IO_IRQ_BANK0",
    "IO_IRQ_QSPI",  "SIO_IRQ_PROC0", "SIO_IRQ_PROC1", "CLOCKS_IRQ", "SPI0_IRQ",     "SPI1_IRQ",    "UART0_IRQ",
    "UART1_IRQ",    "ADC_IRQ_FIFO", "I2C0_IRQ",    "I2C1_IRQ",      "RTC_IRQ",
};

static int irq_count(chip_t *m)
{
    return m->rp2040 ? 32 : (int)(sizeof(rp2350_irqs) / sizeof(rp2350_irqs[0]));
}

static const char *irq_name(chip_t *m, int irq)
{
    if (m->rp2040)
        return irq < (int)(sizeof(rp2040_irqs) / sizeof(rp2040_irqs[0])) ? rp2040_irqs[irq] : "spare";
    return irq < (int)(sizeof(rp2350_irqs) / sizeof(rp2350_irqs[0])) ? rp2350_irqs[irq] : "spare";
}

const char *debug_exception_name(chip_t *m, unsigned n, char *buf, size_t len)
{
    static const char *const names[16] = {"Thread",   "Reset",    "NMI", "HardFault", "MemManage", "BusFault",
                                          "UsageFault", "SecureFault", "",   "",          "",          "SVCall",
                                          "DebugMonitor", "",      "PendSV", "SysTick"};
    if (n < 16)
        snprintf(buf, len, "%s", *names[n] ? names[n] : "reserved");
    else
        snprintf(buf, len, "IRQ %u %s", n - 16, irq_name(m, (int)n - 16));
    return buf;
}

static void view_cores(chip_t *m, rows_t *r)
{
    static const char *const cfsr_names[32] = {
        "IACCVIOL",   "DACCVIOL",  NULL,        "MUNSTKERR", "MSTKERR",    "MLSPERR",  NULL,    "MMARVALID",
        "IBUSERR",    "PRECISERR", "IMPRECISERR", "UNSTKERR", "STKERR",    "LSPERR",   NULL,    "BFARVALID",
        "UNDEFINSTR", "INVSTATE",  "INVPC",     "NOCP",      "STKOF",      NULL,       NULL,    NULL,
        "UNALIGNED",  "DIVBYZERO",
    };
    static const char *const hfsr_names[32] = {
        [1] = "VECTTBL",
        [30] = "FORCED",
        [31] = "DEBUGEVT",
    };
    static const char *const sfsr_names[8] = {"INVEP", "INVIS", "INVER", "AUVIOL", "INVTRAN", "LSPERR", "SFARVALID", "LSERR"};
    char buf[64];
    for (int i = 0; i < 2; i++) {
        cpu_t *c = &m->core[i];
        snprintf(buf, sizeof(buf), "Core %d", i);
        row(r, 0, buf, "%s", cpu_state_name(c));
        note(r, "pc %08x", c->r[15]);
        sym_note(r, c->r[15]);
        row(r, 1, "Mode", "%s", c->ipsr ? "Handler" : "Thread");
        if (c->ipsr)
            note(r, "%s", debug_exception_name(m, c->ipsr, buf, sizeof(buf)));
        if (c->v8)
            row(r, 1, "Security", "%s", c->ns ? "Non-secure" : "Secure");
        row(r, 1, "Privilege", "%s", cpu_privileged(c) ? "privileged" : "unprivileged");
        uint32_t control = cpu_debug_read(c, CPU_DREG_CONTROL);
        row(r, 1, "Stack", "%s", (control & 2) && !c->ipsr ? "process (psp)" : "main (msp)");
        note(r, "sp %08x", c->r[13]);
        row(r, 1, "Masks", "primask %u", cpu_debug_read(c, CPU_DREG_PRIMASK) & 1);
        if (c->v8)
            note(r, "basepri 0x%02x, faultmask %u", cpu_debug_read(c, CPU_DREG_BASEPRI),
                 cpu_debug_read(c, CPU_DREG_FAULTMASK) & 1);
        row(r, 1, "VTOR", "%08x", c->vtor);
        if (c->v8)
            note(r, "Non-secure %08x", c->vtor_ns);
        row(r, 1, "Active", "%s", "");
        for (unsigned n = 1; n < MAX_EXC; n++)
            if ((c->active[n / 32] >> (n % 32)) & 1)
                item(r, "%s", debug_exception_name(m, n, buf, sizeof(buf)));
        if (c->active_ns)
            item(r, "Non-secure %08x", c->active_ns);
        none_if_empty(r);
        row(r, 1, "Pending", "%s", "");
        if (c->pend_nmi)
            item(r, "NMI");
        if (c->pend_pendsv || c->pend_pendsv_ns)
            item(r, "PendSV");
        if (c->pend_systick || c->pend_systick_ns)
            item(r, "SysTick");
        int irqs = __builtin_popcount(c->nvic_pend[0]) + __builtin_popcount(c->nvic_pend[1]);
        if (irqs)
            item(r, "%d IRQ%s", irqs, irqs == 1 ? "" : "s");
        none_if_empty(r);
        for (int bank = 0; bank < (c->v8 ? 2 : 1); bank++) {
            const systick_t *st = &c->syst[bank];
            uint32_t cvr = 0;
            bool ok = true;
            cvr = probe_read(c, bank ? 0xe002e018u : 0xe000e018u, 4, &ok);
            row(r, 1, bank ? "SysTick (NS)" : "SysTick", "%s", (st->csr & 1) ? "counting" : "off");
            note(r, "reload %u, current %u", st->rvr & 0xffffff, ok ? cvr : 0);
            flag(r, st->csr & 2, "interrupts");
            note(r, "%s", (st->csr & 4) ? "processor clock" : "reference tick");
        }
        if (c->v8) {
            row(r, 1, "CFSR", "%08x", c->cfsr);
            bits(r, c->cfsr, cfsr_names, 32);
            row(r, 1, "HFSR", "%08x", c->hfsr);
            bits(r, c->hfsr, hfsr_names, 32);
            if (c->cfsr & 0x80)
                row(r, 1, "MMFAR", "%08x", c->mmfar);
            if (c->cfsr & 0x8000)
                row(r, 1, "BFAR", "%08x", c->bfar);
            row(r, 1, "SFSR", "%08x", c->sfsr);
            bits(r, c->sfsr, sfsr_names, 8);
            if (c->sfsr & 0x40)
                row(r, 1, "SFAR", "%08x", c->sfar);
        }
        row(r, 1, "Instructions", "%llu", (unsigned long long)c->insns);
    }
}

static void view_irqs(chip_t *m, rows_t *r)
{
    char buf[32];
    for (int i = 0; i < 2; i++) {
        cpu_t *c = &m->core[i];
        snprintf(buf, sizeof(buf), "Core %d", i);
        int enabled = __builtin_popcount(c->nvic_en[0]) + __builtin_popcount(c->nvic_en[1]);
        int pending = __builtin_popcount(c->nvic_pend[0]) + __builtin_popcount(c->nvic_pend[1]);
        row(r, 0, buf, "%d enabled, %d pending", enabled, pending);
        uint64_t lines = m->irq_ext | m->irq_core_ext[i];
        for (int n = 0; n < irq_count(m); n++) {
            bool en = (c->nvic_en[n / 32] >> (n % 32)) & 1, pend = (c->nvic_pend[n / 32] >> (n % 32)) & 1;
            bool act = (c->active[(n + 16) / 32] >> ((n + 16) % 32)) & 1, line = (lines >> n) & 1;
            if (!en && !pend && !act && !line)
                continue;
            snprintf(buf, sizeof(buf), "%d", n);
            row(r, 1, buf, "%s", irq_name(m, n));
            flag(r, en, "enabled");
            flag(r, pend, "pending");
            flag(r, act, "active");
            flag(r, line, "asserted");
            note(r, "priority 0x%02x", c->nvic_pri[n]);
            flag(r, c->v8 && ((c->nvic_itns[n / 32] >> (n % 32)) & 1), "Non-secure");
        }
    }
}

static void func_name(chip_t *m, unsigned pin, unsigned f, char *buf, size_t len)
{
    static const char *const spi_role[4] = {"RX", "CSn", "SCK", "TX"};
    static const char *const uart_role[4] = {"TX", "RX", "CTS", "RTS"};
    unsigned uart = ((pin + 4) >> 3) & 1;
    switch (f) {
    case FUNC_SPI: snprintf(buf, len, "SPI%u %s", (pin >> 3) & 1, spi_role[pin & 3]); break;
    case FUNC_UART: snprintf(buf, len, "UART%u %s", uart, uart_role[pin & 3]); break;
    case FUNC_UART_AUX: snprintf(buf, len, "UART%u %s (aux)", uart, (pin & 1) ? "RX" : "TX"); break;
    case FUNC_I2C: snprintf(buf, len, "I2C%u %s", (pin >> 1) & 1, (pin & 1) ? "SCL" : "SDA"); break;
    case FUNC_PWM:
        snprintf(buf, len, "PWM %u%c", pin < 32 ? (pin >> 1) & 7 : 8 + ((pin >> 1) & 3), 'A' + (pin & 1));
        break;
    case FUNC_SIO: snprintf(buf, len, "SIO"); break;
    case FUNC_PIO0:
    case FUNC_PIO1:
    case FUNC_PIO2: snprintf(buf, len, "PIO%u", f - FUNC_PIO0); break;
    case FUNC_XIP_CS1:
        snprintf(buf, len, "%s", pin == 0 || pin == 8 || pin == 19 || pin == 47 ? "QMI CS1n"
                                 : pin >= 20 && pin <= 25                       ? "clock"
                                                                                : "USB");
        break;
    case FUNC_USB: snprintf(buf, len, "USB"); break;
    case FUNC_HSTX: snprintf(buf, len, "%s", !m->rp2040 && pin >= 12 && pin <= 19 ? "HSTX" : "function 0"); break;
    case 0x1e: snprintf(buf, len, "clock"); break;
    case FUNC_NULL: snprintf(buf, len, "none"); break;
    default: snprintf(buf, len, "function %u", f); break;
    }
}

static void view_gpio(chip_t *m, rows_t *r)
{
    static const char *const over[4] = {NULL, "inverted", "forced low", "forced high"};
    static const char *const irqs[4] = {"level low", "level high", "edge low", "edge high"};
    unsigned n = m->board->num_gpio;
    uint64_t in = gpio_in_all(m);
    row(r, 0, "Bank 0", "%u pins", n);
    char name[16], func[32];
    for (unsigned pin = 0; pin < n; pin++) {
        const gpio_pin_t *g = &m->gpio[pin];
        unsigned f = g->ctrl & 0x1f;
        uint32_t pad = m->pads[pin];
        snprintf(name, sizeof(name), "GPIO %u", pin);
        row(r, 1, name, "%s", ((in >> pin) & 1) ? "high" : "low");
        func_name(m, pin, f, func, sizeof(func));
        note(r, "%s", func);
        if (f == FUNC_SIO)
            note(r, "%s", (m->sio_oe[pin >> 5] >> (pin & 31)) & 1 ? "output" : "input");
        flag(r, pad & PAD_PUE, "pull-up");
        flag(r, pad & PAD_PDE, "pull-down");
        flag(r, !(pad & PAD_IE), "input off");
        flag(r, pad & PAD_OD, "output off");
        flag(r, !m->rp2040 && (pad & PAD_ISO), "isolated");
        if (over[(g->ctrl >> 12) & 3])
            note(r, "output %s", over[(g->ctrl >> 12) & 3]);
        if (over[(g->ctrl >> 14) & 3])
            note(r, "enable %s", over[(g->ctrl >> 14) & 3]);
        if (over[(g->ctrl >> 16) & 3])
            note(r, "input %s", over[(g->ctrl >> 16) & 3]);
        if (g->ext_driven)
            note(r, "driven %s by the board", g->ext_level ? "high" : "low");
        for (int core = 0; core < 2; core++) {
            unsigned en = (m->gpio_inte[core][pin / 8] >> (4 * (pin % 8))) & 15;
            for (int k = 0; k < 4; k++)
                if ((en >> k) & 1)
                    note(r, "core %d IRQ on %s", core, irqs[k]);
        }
    }
}

// The GPIOs set to the function with the given instance, as in "GPIO 0 TX".
static void pins_row(chip_t *m, rows_t *r, unsigned func, unsigned instance)
{
    row(r, 1, "Pins", "%s", "");
    char name[32];
    for (unsigned pin = 0; pin < m->board->num_gpio; pin++) {
        unsigned f = m->gpio[pin].ctrl & 0x1f;
        if (f != func && !(func == FUNC_UART && f == FUNC_UART_AUX))
            continue;
        unsigned inst = func == FUNC_SPI ? (pin >> 3) & 1 : func == FUNC_I2C ? (pin >> 1) & 1 : ((pin + 4) >> 3) & 1;
        if (inst != instance)
            continue;
        func_name(m, pin, f, name, sizeof(name));
        item(r, "GPIO %u %s", pin, strchr(name, ' ') + 1);
    }
    none_if_empty(r);
}

static void fifo_note(rows_t *r, const uint16_t *data, int head, int count, int size)
{
    char text[3 * 16 + 8] = "";
    size_t used = 0;
    for (int i = 0; i < count && i < 16; i++)
        used += (size_t)snprintf(text + used, sizeof(text) - used, "%s%02x", i ? " " : "", data[(head + i) % size] & 0xff);
    if (count > 16)
        snprintf(text + used, sizeof(text) - used, " ...");
    if (count)
        note(r, "%s", text);
}

static void view_uart(chip_t *m, rows_t *r)
{
    static const char *const ints[11] = {"RI", "CTS", "DCD", "DSR", "RX", "TX", "RX timeout", "framing", "parity",
                                         "break", "overrun"};
    char name[16];
    for (int i = 0; i < 2; i++) {
        pl011_t *u = &m->uart[i];
        snprintf(name, sizeof(name), "UART%d", i);
        unsigned divisor = 64 * u->ibrd + u->fbrd;
        unsigned long long baud = divisor ? (unsigned long long)m->peri_hz * 4 / divisor : 0;
        unsigned lcr = u->lcr_h, data = 5 + ((lcr >> 5) & 3);
        char parity = !(lcr & 2) ? 'N' : (lcr & 0x80) ? ((lcr & 4) ? 'S' : 'M') : ((lcr & 4) ? 'E' : 'O');
        unsigned stop = (lcr & 8) ? 2 : 1;
        if (held_in_reset(m, name))
            row(r, 0, name, "held in reset");
        else if (u->cr & 1)
            row(r, 0, name, "%llu baud %u%c%u", baud, data, parity, stop);
        else
            row(r, 0, name, "disabled");
        row(r, 1, "Control", "%08x", u->cr);
        flag(r, u->cr & 1, "enabled");
        flag(r, u->cr & 0x100, "TX on");
        flag(r, u->cr & 0x200, "RX on");
        flag(r, u->cr & 0x80, "loopback");
        flag(r, u->cr & 0x4000, "RTS flow control");
        flag(r, u->cr & 0x8000, "CTS flow control");
        row(r, 1, "Line control", "%08x", lcr);
        note(r, "FIFOs %s", (lcr & 0x10) ? "on" : "off");
        flag(r, lcr & 1, "sending a break");
        row(r, 1, "Baud divisor", "%u + %u/64", u->ibrd, u->fbrd);
        row(r, 1, "TX FIFO", "%d of 32", u->txn);
        if (u->txq_n)
            note(r, "%u bytes still leaving the pin", u->txq_n);
        row(r, 1, "RX FIFO", "%d of 32", u->rxn);
        fifo_note(r, u->rxf, u->rxh, u->rxn, 32);
        row(r, 1, "Arriving", "%u bytes", u->line_n);
        row(r, 1, "Interrupts", "%03x", u->ris & 0x7ff);
        bits(r, u->ris, ints, 11);
        note(r, "mask %03x", u->imsc & 0x7ff);
        row(r, 1, "DMA", "%s", (u->dmacr & 3) == 3 ? "TX and RX" : (u->dmacr & 2) ? "TX" : (u->dmacr & 1) ? "RX" : "off");
        pins_row(m, r, FUNC_UART, (unsigned)i);
    }
}

static void view_spi(chip_t *m, rows_t *r)
{
    static const char *const frames[4] = {"Motorola SPI", "TI synchronous serial", "National Microwire", "reserved"};
    static const char *const status[5] = {"TX empty", "TX not full", "RX not empty", "RX full", "busy"};
    static const char *const ints[4] = {"RX overrun", "RX timeout", "RX", "TX"};
    char name[16];
    for (int i = 0; i < 2; i++) {
        pl022_t *s = &m->spi[i];
        snprintf(name, sizeof(name), "SPI%d", i);
        unsigned scr = (s->cr0 >> 8) & 0xff;
        unsigned long long rate = s->cpsr ? m->peri_hz / ((unsigned long long)s->cpsr * (1 + scr)) : 0;
        char f[32];
        if (held_in_reset(m, name))
            row(r, 0, name, "held in reset");
        else if (s->cr1 & 2)
            row(r, 0, name, "%s %s", hz(rate, f, sizeof(f)), (s->cr1 & 4) ? "slave" : "master");
        else
            row(r, 0, name, "disabled");
        row(r, 1, "Format", "%u-bit", (s->cr0 & 15) + 1);
        note(r, "%s", frames[(s->cr0 >> 4) & 3]);
        note(r, "mode %u", ((s->cr0 >> 6) & 1) * 2 + ((s->cr0 >> 7) & 1));
        flag(r, s->cr1 & 1, "loopback");
        row(r, 1, "Clock", "%s", hz(rate, f, sizeof(f)));
        note(r, "prescale %u, SCR %u", s->cpsr, scr);
        row(r, 1, "TX FIFO", "%d of 8", s->txn);
        row(r, 1, "RX FIFO", "%d of 8", s->rxn);
        fifo_note(r, s->rxf, s->rxh, s->rxn, 8);
        uint32_t sr = pl022_read(m, s, 0x00c, true);
        row(r, 1, "Status", "%02x", sr);
        bits(r, sr, status, 5);
        row(r, 1, "Interrupts", "%x", s->ris & 15);
        bits(r, s->ris, ints, 4);
        note(r, "mask %x", s->imsc & 15);
        row(r, 1, "DMA", "%s", (s->dmacr & 3) == 3 ? "TX and RX" : (s->dmacr & 2) ? "TX" : (s->dmacr & 1) ? "RX" : "off");
        pins_row(m, r, FUNC_SPI, (unsigned)i);
    }
}

static void view_i2c(chip_t *m, rows_t *r)
{
    static const char *const ints[13] = {"RX under", "RX over", "RX full", "TX over", "TX empty", "read request",
                                         "TX abort", "RX done", "activity", "stop", "start", "general call",
                                         "restart"};
    static const char *const aborts[17] = {"7-bit address not acknowledged", "10-bit address 1 not acknowledged",
                                           "10-bit address 2 not acknowledged", "data not acknowledged",
                                           "general call not acknowledged", "general call read", "high-speed ack",
                                           "START byte ack", "high-speed no restart", "START byte no restart",
                                           "10-bit read no restart", "master disabled", "arbitration lost",
                                           "slave flushed TX FIFO", "slave arbitration lost", "slave read in TX",
                                           "user abort"};
    char name[16];
    for (int i = 0; i < 2; i++) {
        dw_i2c_t *s = &m->i2c[i];
        snprintf(name, sizeof(name), "I2C%d", i);
        bool fast = ((s->con >> 1) & 3) >= 2;
        uint32_t hcnt = fast ? s->fs_hcnt : s->ss_hcnt, lcnt = fast ? s->fs_lcnt : s->ss_lcnt;
        unsigned long long rate = hcnt + lcnt ? m->sys_hz / (hcnt + lcnt) : 0;
        char f[32];
        if (held_in_reset(m, name))
            row(r, 0, name, "held in reset");
        else if (s->enable & 1)
            row(r, 0, name, "%s %s", (s->con & 1) ? "master" : "slave", hz(rate, f, sizeof(f)));
        else
            row(r, 0, name, "disabled");
        row(r, 1, "Control", "%08x", s->con);
        note(r, "%s mode", fast ? "fast" : "standard");
        flag(r, !(s->con & 0x40), "slave enabled");
        flag(r, s->con & 0x10, "10-bit addresses");
        row(r, 1, "Target", "0x%02x", s->tar & 0x3ff);
        if (!(s->con & 0x40))
            row(r, 1, "Own address", "0x%02x", s->sar & 0x3ff);
        row(r, 1, "Clock", "%s", hz(rate, f, sizeof(f)));
        note(r, "high %u, low %u cycles", hcnt, lcnt);
        row(r, 1, "TX FIFO", "%d of 16", s->txn);
        row(r, 1, "RX FIFO", "%d of 16", s->rxn);
        row(r, 1, "Transfer", "%s", !s->active ? "idle" : s->in_read ? "reading" : "writing");
        row(r, 1, "Interrupts", "%04x", s->raw_intr & 0x1fff);
        bits(r, s->raw_intr, ints, 13);
        note(r, "mask %04x", s->intr_mask & 0x1fff);
        if (s->abrt_source) {
            row(r, 1, "Abort", "%08x", s->abrt_source);
            bits(r, s->abrt_source, aborts, 17);
        }
        pins_row(m, r, FUNC_I2C, (unsigned)i);
    }
}

// One PIO instruction as pioasm writes it, given the state machine's side-set settings.
static void pio_disasm(uint16_t ins, unsigned sideset_count, bool sideset_opt, bool v1, char *buf, size_t len)
{
    static const char *const jmp_cond[8] = {"", "!x, ", "x--, ", "!y, ", "y--, ", "x!=y, ", "pin, ", "!osre, "};
    static const char *const in_src[8] = {"pins", "x", "y", "null", "?", "?", "isr", "osr"};
    static const char *const out_dst[8] = {"pins", "x", "y", "null", "pindirs", "pc", "isr", "exec"};
    static const char *const mov_dst[8] = {"pins", "x", "y", "pindirs", "exec", "pc", "isr", "osr"};
    static const char *const mov_src[8] = {"pins", "x", "y", "null", "?", "status", "isr", "osr"};
    static const char *const mov_op[4] = {"", "~", "::", "?"};
    static const char *const set_dst[8] = {"pins", "x", "y", "?", "pindirs", "?", "?", "?"};
    static const char *const wait_src[4] = {"gpio", "pin", "irq", "jmppin"};
    static const char *const irq_mode[4] = {"", " prev", " rel", " next"};
    unsigned op = ins >> 13, arg1 = (ins >> 5) & 7, arg2 = ins & 0x1f;
    size_t n = 0;
    switch (op) {
    case 0: n = (size_t)snprintf(buf, len, "jmp %s%u", jmp_cond[arg1], arg2); break;
    case 1: {
        unsigned src = (ins >> 5) & 3, index = arg2;
        if (src == 2)
            n = (size_t)snprintf(buf, len, "wait %u irq %u%s", (ins >> 7) & 1, index & 7,
                                 irq_mode[v1 ? (index >> 3) & 3 : (index & 0x10) ? 2 : 0]);
        else
            n = (size_t)snprintf(buf, len, "wait %u %s %u", (ins >> 7) & 1, wait_src[src], index);
        break;
    }
    case 2: n = (size_t)snprintf(buf, len, "in %s, %u", in_src[arg1], arg2 ? arg2 : 32); break;
    case 3: n = (size_t)snprintf(buf, len, "out %s, %u", out_dst[arg1], arg2 ? arg2 : 32); break;
    case 4:
        if (v1 && (ins & 0x10))
            n = (size_t)snprintf(buf, len, (ins & 0x80) ? "mov osr, rxfifo[%s%u]" : "mov rxfifo[%s%u], isr",
                                 (ins & 8) ? "" : "y", (ins & 8) ? ins & 3 : 0);
        else if (ins & 0x80)
            n = (size_t)snprintf(buf, len, "pull%s %s", (ins & 0x40) ? " ifempty" : "", (ins & 0x20) ? "block" : "noblock");
        else
            n = (size_t)snprintf(buf, len, "push%s %s", (ins & 0x40) ? " iffull" : "", (ins & 0x20) ? "block" : "noblock");
        break;
    case 5:
        if ((ins & 0xff) == 0x42)
            n = (size_t)snprintf(buf, len, "nop");
        else
            n = (size_t)snprintf(buf, len, "mov %s, %s%s", mov_dst[arg1], mov_op[(ins >> 3) & 3], mov_src[ins & 7]);
        break;
    case 6:
        n = (size_t)snprintf(buf, len, "irq %s%u%s", (ins & 0x40) ? "clear " : (ins & 0x20) ? "wait " : "",
                             arg2 & 7, irq_mode[v1 ? (arg2 >> 3) & 3 : (arg2 & 0x10) ? 2 : 0]);
        break;
    default: n = (size_t)snprintf(buf, len, "set %s, %u", set_dst[arg1], arg2); break;
    }
    unsigned field = (ins >> 8) & 0x1f, delay_bits = 5 - sideset_count;
    unsigned delay = field & ((1u << delay_bits) - 1);
    if (sideset_count && n < len) {
        unsigned side = field >> delay_bits;
        unsigned value_bits = sideset_count - (sideset_opt ? 1 : 0);
        bool present = !sideset_opt || (side >> value_bits) & 1;
        if (present)
            n += (size_t)snprintf(buf + n, len - n, " side %u", side & ((1u << value_bits) - 1));
    }
    if (delay && n < len)
        snprintf(buf + n, len - n, " [%u]", delay);
}

static void view_pio(chip_t *m, rows_t *r)
{
    char name[24], text[64];
    for (int idx = 0; idx < (m->rp2040 ? 2 : 3); idx++) {
        pio_t *p = &m->pio[idx];
        snprintf(name, sizeof(name), "PIO%d", idx);
        if (held_in_reset(m, name))
            row(r, 0, name, "held in reset");
        else
            row(r, 0, name, "%d of 4 running", __builtin_popcount(p->ctrl & 15));
        for (int i = 0; i < 4; i++) {
            pio_sm_t *s = &p->sm[i];
            unsigned sideset = (s->pinctrl >> 29) & 7;
            bool opt = (s->execctrl >> 30) & 1;
            bool running = (p->ctrl >> i) & 1;
            snprintf(name, sizeof(name), "SM %d", i);
            row(r, 1, name, "%s", running ? "running" : "stopped");
            // A state machine as reset says no more than that it is stopped.
            if (!running && s->clkdiv == 0x10000 && s->execctrl == 0x1f000 && s->shiftctrl == 0xc0000 &&
                s->pinctrl == 0x14000000 && !s->pc && !s->x && !s->y && !s->txn && !s->rxn)
                continue;
            pio_disasm(p->instr[s->pc & 31], sideset, opt, !m->rp2040, text, sizeof(text));
            note(r, "pc %u: %s", s->pc & 31, text);
            flag(r, s->stalled || s->push_stall, "stalled");
            unsigned div_int = s->clkdiv >> 16, div_frac = (s->clkdiv >> 8) & 0xff;
            double div = (div_int ? div_int : 65536) + div_frac / 256.0;
            row(r, 2, "Clock divider", "%u + %u/256", div_int, div_frac);
            note(r, "%s", hz((uint64_t)((double)m->sys_hz / div), text, sizeof(text)));
            row(r, 2, "Wrap", "%u to %u", (s->execctrl >> 7) & 31, (s->execctrl >> 12) & 31);
            row(r, 2, "X", "%08x", s->x);
            row(r, 2, "Y", "%08x", s->y);
            row(r, 2, "ISR", "%08x", s->isr);
            note(r, "%d bits shifted in", s->isr_count);
            row(r, 2, "OSR", "%08x", s->osr);
            note(r, "%d bits shifted out", s->osr_count);
            row(r, 2, "TX FIFO", "%d", s->txn);
            row(r, 2, "RX FIFO", "%d", s->rxn);
            row(r, 2, "Pins", "in %u", (s->pinctrl >> 15) & 31);
            note(r, "out %u+%u, set %u+%u, side-set %u+%u", s->pinctrl & 31, (s->pinctrl >> 20) & 63,
                 (s->pinctrl >> 5) & 31, (s->pinctrl >> 26) & 7, (s->pinctrl >> 10) & 31, sideset);
            row(r, 2, "Shift", "%08x", s->shiftctrl);
            flag(r, s->shiftctrl & (1u << 16), "autopush");
            flag(r, s->shiftctrl & (1u << 17), "autopull");
            note(r, "in %s, out %s", (s->shiftctrl & (1u << 18)) ? "right" : "left",
                 (s->shiftctrl & (1u << 19)) ? "right" : "left");
            flag(r, s->shiftctrl & (1u << 30), "TX FIFO joined");
            flag(r, s->shiftctrl & (1u << 31), "RX FIFO joined");
        }
        row(r, 1, "IRQ flags", "%02x", p->irq & 0xff);
        snprintf(name, sizeof(name), "PIO%d program", idx);
        // The SDK loads programs from the top of instruction memory down, leaving zeros below them.
        int first = 0, end = 32;
        while (end && !p->instr[end - 1])
            end--;
        while (first < end && !p->instr[first])
            first++;
        row(r, 0, name, "%s", end ? "" : "empty");
        unsigned sideset = (p->sm[0].pinctrl >> 29) & 7;
        bool opt = (p->sm[0].execctrl >> 30) & 1;
        for (int i = first; i < end; i++) {
            snprintf(name, sizeof(name), "%d", i);
            row(r, 1, name, "%04x", p->instr[i]);
            pio_disasm(p->instr[i], sideset, opt, !m->rp2040, text, sizeof(text));
            note(r, "%s", text);
        }
    }
}

static const char *dreq_name(unsigned treq, char *buf, size_t len)
{
    static const char *const fixed[] = {
        [24] = "SPI0_TX",  [25] = "SPI0_RX",  [26] = "SPI1_TX",   [27] = "SPI1_RX",   [28] = "UART0_TX",
        [29] = "UART0_RX", [30] = "UART1_TX", [31] = "UART1_RX",  [44] = "I2C0_TX",   [45] = "I2C0_RX",
        [46] = "I2C1_TX",  [47] = "I2C1_RX",  [48] = "ADC",       [49] = "XIP_STREAM", [50] = "XIP_QMITX",
        [51] = "XIP_QMIRX", [52] = "HSTX",    [53] = "CORESIGHT", [54] = "SHA256",
    };
    if (treq < 24)
        snprintf(buf, len, "PIO%u_%s%u", treq / 8, (treq & 4) ? "RX" : "TX", treq & 3);
    else if (treq >= 32 && treq < 44)
        snprintf(buf, len, "PWM_WRAP%u", treq - 32);
    else if (treq >= 59 && treq < 63)
        snprintf(buf, len, "timer %u", treq - 59);
    else if (treq == 63)
        snprintf(buf, len, "unpaced");
    else if (treq < sizeof(fixed) / sizeof(fixed[0]) && fixed[treq])
        snprintf(buf, len, "%s", fixed[treq]);
    else
        snprintf(buf, len, "DREQ %u", treq);
    return buf;
}

static void view_dma(chip_t *m, rows_t *r)
{
    static const char *const sizes[4] = {"bytes", "halfwords", "words", "?"};
    int channels = m->rp2040 ? 12 : 16, busy = 0;
    for (int i = 0; i < channels; i++)
        busy += (m->dma.ch[i].ctrl >> 26) & 1;
    row(r, 0, "Channels", "%d busy", busy);
    flag(r, held_in_reset(m, "DMA"), "held in reset");
    char name[16], treq[24];
    for (int i = 0; i < channels; i++) {
        dma_ch_t *c = &m->dma.ch[i];
        // Channels as reset chain to themselves and have nothing else set.
        if (c->ctrl == (uint32_t)i << 13 && !c->trans_count && !c->count_reload && !c->read_addr && !c->write_addr)
            continue;
        uint32_t ctrl = c->ctrl;
        snprintf(name, sizeof(name), "Channel %d", i);
        row(r, 1, name, "%s", (ctrl >> 26) & 1 ? "busy" : (ctrl & 1) ? "enabled" : "off");
        note(r, "%s", dreq_name((ctrl >> 17) & 63, treq, sizeof(treq)));
        note(r, "%u %s left", c->trans_count & 0x0fffffff, sizes[(ctrl >> 2) & 3]);
        row(r, 2, "Read", "%08x", c->read_addr);
        sym_note(r, c->read_addr);
        note(r, "%s", (ctrl & 0x10) ? ((ctrl & 0x20) && !m->rp2040 ? "decrementing" : "incrementing") : "fixed");
        row(r, 2, "Write", "%08x", c->write_addr);
        sym_note(r, c->write_addr);
        note(r, "%s", (ctrl & 0x40) ? ((ctrl & 0x80) && !m->rp2040 ? "decrementing" : "incrementing") : "fixed");
        row(r, 2, "Count", "%u", c->trans_count & 0x0fffffff);
        note(r, "reload %u", c->count_reload & 0x0fffffff);
        if (!m->rp2040 && (c->count_reload >> 28) == 1)
            note(r, "triggers itself");
        else if (!m->rp2040 && (c->count_reload >> 28) == 15)
            note(r, "endless");
        row(r, 2, "Control", "%08x", m->rp2040 ? m->rp.dma_ctrl[i] | ((ctrl >> 26) & 1) << 24 : ctrl);
        if ((ctrl >> 8) & 15)
            note(r, "%s ring of %u bytes", (ctrl & 0x1000) ? "write" : "read", 1u << ((ctrl >> 8) & 15));
        if ((unsigned)((ctrl >> 13) & 15) != (unsigned)i)
            note(r, "chains to %u", (ctrl >> 13) & 15);
        flag(r, ctrl & 2, "high priority");
        flag(r, ctrl & (1u << 23), "IRQ quiet");
        flag(r, ctrl & (1u << 24), "byte swap");
        flag(r, ctrl & (1u << 25), "sniffed");
        flag(r, ctrl & (1u << 29), "write error");
        flag(r, ctrl & (1u << 30), "read error");
    }
    row(r, 0, "Interrupts", "%04x", m->dma.intr);
    for (int i = 0; i < (m->rp2040 ? 2 : 4); i++) {
        snprintf(name, sizeof(name), "IRQ %d", i);
        row(r, 1, name, "enabled %04x", m->dma.inte[i]);
        note(r, "forced %04x, status %04x", m->dma.intf[i], (m->dma.intr | m->dma.intf[i]) & m->dma.inte[i]);
    }
}

static void view_pwm(chip_t *m, rows_t *r)
{
    static const char *const modes[4] = {"free-running", "gated by B", "counts B rising edges", "counts B falling edges"};
    int slices = m->rp2040 ? 8 : 12;
    row(r, 0, "Slices", "%d running", __builtin_popcount(m->pwm.en & ((1u << slices) - 1)));
    flag(r, held_in_reset(m, "PWM"), "held in reset");
    char name[16], f[32];
    for (int i = 0; i < slices; i++) {
        pwm_slice_t *s = &m->pwm.s[i];
        bool on = s->csr & 1;
        if (!on && s->top == 0xffff && !s->cc && s->div == 0x10 && !(s->csr & ~1u))
            continue;
        unsigned div16 = s->div & 0xfff;
        double div = (div16 ? div16 : 4096) / 16.0;
        double freq = (double)m->sys_hz / div / ((double)s->top + 1) / ((s->csr & 2) ? 2 : 1);
        snprintf(name, sizeof(name), "Slice %d", i);
        row(r, 1, name, "%s", on ? "running" : "stopped");
        note(r, "%s", hz((uint64_t)freq, f, sizeof(f)));
        row(r, 2, "Mode", "%s", modes[(s->csr >> 4) & 3]);
        flag(r, s->csr & 2, "phase correct");
        flag(r, s->csr & 4, "A inverted");
        flag(r, s->csr & 8, "B inverted");
        row(r, 2, "Divider", "%u + %u/16", (s->div >> 4) & 0xff, s->div & 15);
        row(r, 2, "Top", "%u", s->top & 0xffff);
        row(r, 2, "Counter", "%u", pwm_read(m, (uint32_t)i * 0x14 + 0x08) & 0xffff);
        row(r, 2, "A", "%u", s->cc & 0xffff);
        note(r, "%.1f%% duty", 100.0 * (s->cc & 0xffff) / ((double)s->top + 1));
        row(r, 2, "B", "%u", s->cc >> 16);
        note(r, "%.1f%% duty", 100.0 * (s->cc >> 16) / ((double)s->top + 1));
    }
    row(r, 0, "Interrupts", "%03x", m->pwm.intr);
    note(r, "enabled %03x", m->pwm.inte[0]);
}

static void view_timers(chip_t *m, rows_t *r)
{
    char name[16];
    for (int t = 0; t < (m->rp2040 ? 1 : 2); t++) {
        timer_t_ *tm = &m->timer[t];
        uint64_t now = timer_us(m, tm);
        snprintf(name, sizeof(name), m->rp2040 ? "Timer" : "Timer %d", t);
        row(r, 0, name, "%llu us", (unsigned long long)now);
        flag(r, held_in_reset(m, m->rp2040 ? "TIMER" : t ? "TIMER1" : "TIMER0"), "held in reset");
        if (!m->rp2040)
            row(r, 1, "Source", "%s", (tm->source & 1) ? "clk_sys" : "1 us tick");
        row(r, 1, "Paused", "%s", (tm->pause & 1) ? "yes" : "no");
        flag(r, tm->dbgpause & 2, "pauses while core 0 is halted");
        flag(r, tm->dbgpause & 4, "pauses while core 1 is halted");
        for (int a = 0; a < 4; a++) {
            snprintf(name, sizeof(name), "Alarm %d", a);
            bool armed = (tm->armed >> a) & 1;
            row(r, 1, name, "%s", armed ? "armed" : "off");
            note(r, "at %u", tm->alarm[a]);
            if (armed)
                note(r, "in %d us", (int32_t)(tm->alarm[a] - (uint32_t)now));
        }
        row(r, 1, "Interrupts", "%x", tm->intr & 15);
        note(r, "enabled %x, forced %x", tm->inte & 15, tm->intf & 15);
    }
}

static void view_clocks(chip_t *m, rows_t *r)
{
    char f[32];
    row(r, 0, "Frequencies", "%s", "");
    row(r, 1, "xosc", "%s", hz(m->xosc_hz, f, sizeof(f)));
    row(r, 1, "rosc", "%s", hz(m->rosc_hz, f, sizeof(f)));
    row(r, 1, "pll_sys", "%s", hz(m->pll_sys_hz, f, sizeof(f)));
    row(r, 1, "pll_usb", "%s", hz(m->pll_usb_hz, f, sizeof(f)));
    row(r, 1, "clk_ref", "%s", hz(m->ref_hz, f, sizeof(f)));
    row(r, 1, "clk_sys", "%s", hz(m->sys_hz, f, sizeof(f)));
    row(r, 1, "clk_peri", "%s", hz(m->peri_hz, f, sizeof(f)));
    row(r, 1, "clk_usb", "%s", hz(m->usb_hz, f, sizeof(f)));
    row(r, 1, "clk_adc", "%s", hz(m->adc_hz, f, sizeof(f)));
    if (m->rp2040)
        row(r, 1, "clk_rtc", "%s", hz(m->rp.rtc_hz, f, sizeof(f)));
    else
        row(r, 1, "clk_hstx", "%s", hz(m->hstx_hz, f, sizeof(f)));
    row(r, 0, "PLLs", "%s", "");
    for (int i = 0; i < 2; i++) {
        const pll_t *p = i ? &m->pll_usb : &m->pll_sys;
        row(r, 1, i ? "pll_usb" : "pll_sys", "%s", (p->pwr & 1) ? "powered down" : (p->pwr & 0x20) ? "VCO off" : "locked");
        note(r, "reference / %u x %u / %u / %u", p->cs & 0x3f, p->fbdiv & 0xfff, (p->prim >> 16) & 7, (p->prim >> 12) & 7);
        flag(r, p->cs & 0x100, "bypassed");
    }
}

static void view_resets(chip_t *m, rows_t *r)
{
    int count;
    const char *const *names = reset_names(m, &count);
    uint32_t v = resets_reg(m);
    row(r, 0, "RESET", "%08x", v);
    note(r, "%d blocks held in reset", __builtin_popcount(v & ((1u << count) - 1)));
    for (int i = 0; i < count; i++)
        row(r, 1, names[i], "%s", (v >> i) & 1 ? "held in reset" : "running");
}

static void view_watchdog(chip_t *m, rows_t *r)
{
    uint32_t ctrl = watchdog_read(m, 0x00);
    row(r, 0, "Watchdog", "%s", (ctrl >> 30) & 1 ? "counting" : "off");
    row(r, 1, "Time left", "%u", ctrl & 0xffffff);
    note(r, "load %u", m->wd_load & 0xffffff);
    row(r, 1, "Pauses", "%s", "");
    if (ctrl & (1u << 24))
        item(r, "for JTAG");
    if (ctrl & (1u << 25))
        item(r, "while core 0 is halted");
    if (ctrl & (1u << 26))
        item(r, "while core 1 is halted");
    none_if_empty(r);
    row(r, 1, "Last reset", "%s", (m->wd_reason & 2) ? "forced" : (m->wd_reason & 1) ? "timed out" : "not the watchdog");
    char name[16];
    for (int i = 0; i < 8; i++) {
        snprintf(name, sizeof(name), "Scratch %d", i);
        row(r, 1, name, "%08x", m->wd_scratch[i]);
    }
}

static void view_sio(chip_t *m, rows_t *r)
{
    char name[48];
    for (int b = 0; b < (m->rp2040 ? 1 : 2); b++) {
        sio_bank_t *k = &m->sio[b];
        row(r, 0, b ? "Non-secure" : m->rp2040 ? "SIO" : "Secure", "%s", "");
        for (int d = 0; d < 2; d++) {
            sio_fifo_t *f = &k->fifo[d];
            snprintf(name, sizeof(name), "FIFO core %d to %d", d, 1 - d);
            row(r, 1, name, "%d of 8", f->count);
            for (int i = 0; i < f->count; i++)
                note(r, "%08x", f->data[(f->head + i) & 7]);
            flag(r, f->roe, "read when empty");
            flag(r, f->wof, "written when full");
        }
        row(r, 1, "Spinlocks", "%08x", k->spinlocks);
        if (k->spinlocks)
            for (int i = 0; i < 32; i++)
                if ((k->spinlocks >> i) & 1)
                    note(r, "%d", i);
        if (!m->rp2040)
            row(r, 1, "Doorbells", "core 0 %02x, core 1 %02x", k->doorbell[0] & 0xff, k->doorbell[1] & 0xff);
    }
    if (m->rp2040) {
        row(r, 0, "Dividers", "%s", "");
        for (int i = 0; i < 2; i++) {
            snprintf(name, sizeof(name), "Core %d", i);
            row(r, 1, name, "%u / %u", m->rp.div[i].dividend, m->rp.div[i].divisor);
            note(r, "quotient %u, remainder %u", m->rp.div[i].quotient, m->rp.div[i].remainder);
            flag(r, m->rp.div[i].dirty, "result not read");
        }
    }
    row(r, 0, "Interpolators", "%s", "");
    for (int c = 0; c < 2; c++)
        for (int i = 0; i < 2; i++) {
            const interp_t *p = &m->interp[c][i];
            snprintf(name, sizeof(name), "Core %d interp %d", c, i);
            row(r, 1, name, "accum %08x %08x", p->accum[0], p->accum[1]);
            note(r, "base %08x %08x %08x, ctrl %08x %08x", p->base[0], p->base[1], p->base[2], p->ctrl[0], p->ctrl[1]);
        }
}

static void view_adc(chip_t *m, rows_t *r)
{
    unsigned input = (m->adc_cs >> 12) & (m->rp2040 ? 7 : 15);
    unsigned temp = m->rp2040 || m->board->num_gpio <= 30 ? 4 : 8;
    row(r, 0, "ADC", "%s", (m->adc_cs & 1) ? "on" : "off");
    flag(r, held_in_reset(m, "ADC"), "held in reset");
    if (input == temp)
        row(r, 1, "Input", "temperature sensor");
    else
        row(r, 1, "Input", "AIN%u", input);
    row(r, 1, "Free-running", "%s", (m->adc_cs & 8) ? "yes" : "no");
    row(r, 1, "Result", "%u", m->adc_result & 0xfff);
    note(r, "%.3f V", 3.3 * (m->adc_result & 0xfff) / 4096.0);
    row(r, 1, "FIFO", "%s", (m->adc_fcs & 1) ? "on" : "off");
    flag(r, m->adc_fcs & 4, "DMA requests");
    row(r, 1, "Divider", "%u + %u/256", (m->adc_div >> 8) & 0xffff, m->adc_div & 0xff);
}

static void view_usb(chip_t *m, rows_t *r)
{
    static const char *const types[4] = {"control", "isochronous", "bulk", "interrupt"};
    usb_t *u = &m->usb;
    row(r, 0, "Controller", "%s", !(u->main_ctrl & 1) ? "off" : (u->main_ctrl & 2) ? "host" : "device");
    flag(r, held_in_reset(m, "USBCTRL"), "held in reset");
    row(r, 1, "Cable", "%s", u->host_present ? "in a host" : "unplugged");
    row(r, 1, "Pull-up", "%s", u->pullup ? "on" : "off");
    row(r, 1, "State", "%s", u->suspended ? "suspended" : u->connected ? "connected" : "not connected");
    row(r, 1, "Address", "%u", u->addr_endp[0] & 0x7f);
    row(r, 0, "Endpoints", "%s", "");
    char name[16];
    for (unsigned ep = 1; ep < 16; ep++)
        for (int out = 0; out < 2; out++) {
            uint32_t ctrl = rd32le(m->usb_dpram + 8 * ep + 4 * (unsigned)out);
            if (!(ctrl >> 31))
                continue;
            uint32_t buf = rd32le(m->usb_dpram + 0x80 + 8 * ep + 4 * (unsigned)out);
            snprintf(name, sizeof(name), "EP%u %s", ep, out ? "OUT" : "IN");
            row(r, 1, name, "%s", types[(ctrl >> 26) & 3]);
            note(r, "buffer at 0x%03x", ctrl & 0xfc0);
            flag(r, ctrl & (1u << 30), "double-buffered");
            flag(r, buf & (1u << 10), "available");
            flag(r, buf & (1u << 15), "full");
            if (buf & (1u << 10))
                note(r, "%u bytes", buf & 0x3ff);
        }
}

static const struct {
    const char *name;
    void (*fn)(chip_t *m, rows_t *r);
} views[] = {
    {"Cores", view_cores}, {"Interrupts", view_irqs}, {"GPIO", view_gpio},   {"UART", view_uart},
    {"SPI", view_spi},     {"I2C", view_i2c},         {"PIO", view_pio},     {"DMA", view_dma},
    {"PWM", view_pwm},     {"Timers", view_timers},   {"Clocks", view_clocks}, {"Resets", view_resets},
    {"Watchdog", view_watchdog}, {"SIO", view_sio},   {"ADC", view_adc},     {"USB", view_usb},
};

int picocalc_sim_dbg_views(const char **names, int max)
{
    int n = (int)(sizeof(views) / sizeof(views[0]));
    for (int i = 0; i < n && i < max; i++)
        names[i] = views[i].name;
    return n;
}

int picocalc_sim_dbg_view(int view, picocalc_sim_dbg_row_t *rows, int max)
{
    rows_t r = {rows, 0, max};
    picocalc_sim_machine_lock();
    chip_t *m = debug_chip();
    if (m && view >= 0 && view < (int)(sizeof(views) / sizeof(views[0])))
        views[view].fn(m, &r);
    picocalc_sim_machine_unlock();
    return r.n;
}

// ---------------------------------------------------------------------------------------------
// Dump

bool picocalc_sim_dbg_dump(const char *path, uint32_t addr, size_t len)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return false;
    picocalc_sim_machine_lock();
    picocalc_sim_dbg_status_t st;
    picocalc_sim_dbg_status(&st);
    fprintf(f, "%s, %s", st.ready ? (st.rp2040 ? "RP2040" : "RP2350") : "no machine",
            st.halted ? "halted" : "running");
    if (st.halted && st.stop[0])
        fprintf(f, ": %s", st.stop);
    else if (st.halted)
        fprintf(f, " by core %d%s%s", st.stop_core, st.why ? " at a " : "", st.why ? st.why : "");
    fprintf(f, "\nwindow %s, GDB %s\n", st.attached ? "attached" : "watching", st.gdb ? "attached" : "not attached");
    static picocalc_sim_dbg_reg_t regs[64];
    static picocalc_sim_dbg_insn_t code[24];
    static picocalc_sim_dbg_row_t rows[1024];
    for (int core = 0; st.ready && core < 2; core++) {
        fprintf(f, "\n== Core %d: %s\n", core, st.core[core]);
        int n = picocalc_sim_dbg_registers(core, regs, 64);
        for (int i = 0; i < n && i < 64; i++)
            fprintf(f, "%-10s %08x%s", regs[i].name, regs[i].value, i % 4 == 3 || i == n - 1 ? "\n" : "  ");
        uint32_t pc = 0;
        debug_read_reg(core, CPU_DREG_PC, &pc);
        int count = picocalc_sim_dbg_disassemble(core, picocalc_sim_dbg_back(core, pc, 8), 24, code);
        for (int i = 0; i < count; i++) {
            const picocalc_sim_dbg_insn_t *in = &code[i];
            if (in->label[0])
                fprintf(f, "             <%s>:\n", in->label);
            char raw[16];
            snprintf(raw, sizeof(raw), in->len == 4 ? "%04x %04x" : "%04x", in->hw[0], in->hw[1]);
            fprintf(f, "%s %08x  %-10s %s%s%s\n", in->addr == pc ? "=>" : "  ", in->addr, raw, in->text,
                    in->comment[0] ? "\t@ " : "", in->comment);
        }
        static picocalc_sim_dbg_frame_t frames[64];
        int nframes = picocalc_sim_dbg_calls(core, frames, 64);
        fprintf(f, "Calls:\n");
        for (int i = 0; i < nframes; i++) {
            char line[256];
            fprintf(f, "  %s\n", picocalc_sim_dbg_frame_text(i, &frames[i], i ? &frames[i - 1] : NULL, line, sizeof(line)));
        }
    }
    const char *names[32];
    int nviews = picocalc_sim_dbg_views(names, 32);
    for (int v = 0; st.ready && v < nviews; v++) {
        fprintf(f, "\n== %s\n", names[v]);
        int n = picocalc_sim_dbg_view(v, rows, 1024);
        for (int i = 0; i < n && i < 1024; i++)
            fprintf(f, "%*s%s%s%s%s%s\n", 2 * rows[i].depth, "", rows[i].name, rows[i].value[0] ? ": " : "",
                    rows[i].value, rows[i].note[0] ? "  -- " : "", rows[i].note);
    }
    if (st.ready && len)
        fprintf(f, "\n== Memory\n");
    for (size_t done = 0; st.ready && done < len; done += 16) {
        uint8_t bytes[16];
        bool valid[16];
        picocalc_sim_dbg_peek(0, addr + (uint32_t)done, bytes, valid, 16);
        fprintf(f, "%08x ", addr + (uint32_t)done);
        for (int i = 0; i < 16 && done + (size_t)i < len; i++)
            fprintf(f, valid[i] ? " %02x" : " ??", bytes[i]);
        fprintf(f, "\n");
    }
    picocalc_sim_machine_unlock();
    return fclose(f) == 0;
}
