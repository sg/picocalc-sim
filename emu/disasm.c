#include "disasm.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// Decoding follows the Armv8-M and Armv6-M Architecture Reference Manuals' Thumb encoding tables.
// Where objdump picks one of several equivalent spellings, such as push for a store multiple to
// the stack, the same spelling is used here.

typedef struct {
    disasm_insn_t *o;
    uint32_t addr;
    unsigned flags;
    // Condition of the instruction inside an IT block, or -1 outside one.
    int cond;
    size_t n;
} dis_t;

static const char *const reg_names[16] = {"r0", "r1", "r2",  "r3",  "r4",  "r5", "r6", "r7",
                                          "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc"};
static const char *const cond_names[16] = {"eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc",
                                           "hi", "ls", "ge", "lt", "gt", "le", "al", "<und>"};
static const char *const shift_names[4] = {"lsl", "lsr", "asr", "ror"};

#define R(n) reg_names[(n) & 15]

static void put(dis_t *d, const char *fmt, ...)
{
    if (d->n >= sizeof d->o->text)
        return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(d->o->text + d->n, sizeof d->o->text - d->n, fmt, ap);
    va_end(ap);
    if (k > 0)
        d->n += (size_t)k;
}

static void note(dis_t *d, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d->o->comment, sizeof d->o->comment, fmt, ap);
    va_end(ap);
}

// objdump shows an immediate again in hex once it is too large to read easily in decimal.
static void note_value(dis_t *d, int32_t v)
{
    if (v > 32 || v < -16)
        note(d, "0x%x", (uint32_t)v);
}

// The mnemonic with its flag-setting S, the IT block's condition and a width or type qualifier, as
// in adds, addeq and ldrsbeq.w.
static void mn(dis_t *d, const char *name, bool s, const char *q)
{
    put(d, "%s%s%s%s", name, s ? "s" : "", d->cond >= 0 ? cond_names[d->cond] : "", q ? q : "");
}

static void mnt(dis_t *d, const char *name, bool s, const char *q)
{
    mn(d, name, s, q);
    put(d, "\t");
}

static void undefined(dis_t *d, uint32_t insn, unsigned len)
{
    d->o->undefined = true;
    d->o->text[0] = 0;
    d->n = 0;
    note(d, len == 2 ? "<UNDEFINED> instruction: 0x%04x" : "<UNDEFINED> instruction: 0x%08x", insn);
}

static void reglist(dis_t *d, unsigned mask)
{
    put(d, "{");
    bool first = true;
    for (unsigned i = 0; i < 16; i++) {
        if (mask & (1u << i)) {
            put(d, "%s%s", first ? "" : ", ", R(i));
            first = false;
        }
    }
    put(d, "}");
}

static void branch(dis_t *d, uint32_t target, disasm_kind_t kind)
{
    d->o->kind = kind;
    d->o->target = target;
    put(d, "0x%x", target);
}

static void literal(dis_t *d, uint32_t target)
{
    d->o->kind = DISASM_LITERAL;
    d->o->target = target;
}

static void shift_imm(dis_t *d, unsigned type, unsigned imm)
{
    if (type == 0 && imm == 0)
        return;
    if (type == 3 && imm == 0)
        put(d, ", rrx");
    else
        put(d, ", %s #%u", shift_names[type], imm == 0 ? 32 : imm);
}

static uint32_t thumb_expand_imm(uint32_t imm12)
{
    uint32_t b = imm12 & 0xff;
    if ((imm12 >> 10) == 0) {
        switch ((imm12 >> 8) & 3) {
        case 0: return b;
        case 1: return b << 16 | b;
        case 2: return b << 24 | b << 8;
        default: return b * 0x01010101u;
        }
    }
    uint32_t v = 0x80 | (imm12 & 0x7f);
    unsigned rot = imm12 >> 7;
    return v >> rot | v << (32 - rot);
}

static void imm_value(dis_t *d, uint32_t v)
{
    put(d, "#%u", v);
    if (v > 32)
        note(d, "0x%x", v);
}

// [rn, #imm] with objdump's spelling of each indexing form. A zero offset subtracted is written
// as #-0 by the dual and floating-point forms, which also drop the writeback mark of a zero added.
static void address_imm_as(dis_t *d, unsigned rn, bool p, bool u, bool w, uint32_t imm, bool dual)
{
    int32_t off = u ? (int32_t)imm : -(int32_t)imm;
    const char *sign = u ? "" : "-";
    if (!p)
        put(d, "[%s], #%s%u", R(rn), sign, imm);
    else if (imm == 0 && (!dual || u))
        put(d, "[%s]%s", R(rn), w && !dual ? "!" : "");
    else
        put(d, "[%s, #%s%u]%s", R(rn), sign, imm, w ? "!" : "");
    if (rn == 15) {
        uint32_t target = ((d->addr + 4) & ~3u) + (uint32_t)off;
        literal(d, target);
        note(d, "0x%x", target);
    } else {
        note_value(d, off);
    }
}

static void address_imm(dis_t *d, unsigned rn, bool p, bool u, bool w, uint32_t imm)
{
    address_imm_as(d, rn, p, u, w, imm, false);
}

static void excl_address(dis_t *d, unsigned rn, unsigned off)
{
    if (off)
        put(d, "[%s, #%u]", R(rn), off);
    else
        put(d, "[%s]", R(rn));
    note_value(d, (int32_t)off);
}

// ---- 16-bit instructions ----

static void t16_it_hint(dis_t *d, uint16_t hw)
{
    unsigned firstcond = (hw >> 4) & 15, mask = hw & 15;
    if (mask == 0) {
        static const char *const hints[] = {"nop", "yield", "wfe", "wfi", "sev", "sevl"};
        unsigned op = (hw >> 4) & 15;
        if (op < 6) {
            mn(d, hints[op], false, NULL);
        } else {
            mnt(d, "nop", false, NULL);
            put(d, "{%u}", op);
        }
        return;
    }
    if (d->flags & DISASM_V6M) {
        undefined(d, hw, 2);
        return;
    }
    char x[4] = {0};
    unsigned n = 0;
    for (int bit = 3; bit > 0; bit--) {
        // the lowest set bit ends the block
        if ((mask & ((1u << bit) - 1)) == 0)
            break;
        x[n++] = ((mask >> bit) & 1) == (firstcond & 1) ? 't' : 'e';
    }
    put(d, "it%s\t%s", x, cond_names[firstcond]);
}

static void t16_misc(dis_t *d, uint16_t hw)
{
    bool v6m = d->flags & DISASM_V6M;
    unsigned op = (hw >> 5) & 0x7f;
    unsigned rd = hw & 7, rm = (hw >> 3) & 7;
    if ((op & 0x7c) == 0x00) {
        mnt(d, "add", false, NULL);
        put(d, "sp, #%u", (hw & 0x7f) * 4);
        note_value(d, (hw & 0x7f) * 4);
        return;
    }
    if ((op & 0x7c) == 0x04) {
        mnt(d, "sub", false, NULL);
        put(d, "sp, #%u", (hw & 0x7f) * 4);
        note_value(d, (hw & 0x7f) * 4);
        return;
    }
    if ((op & 0x28) == 0x08) {
        if (v6m) {
            undefined(d, hw, 2);
            return;
        }
        unsigned imm = ((hw >> 9) & 1) << 6 | ((hw >> 3) & 0x1f) << 1;
        put(d, "%s\t", (hw & 0x800) ? "cbnz" : "cbz");
        put(d, "%s, ", R(rd));
        branch(d, d->addr + 4 + imm, DISASM_BRANCH);
        return;
    }
    if ((op & 0x78) == 0x10) {
        static const char *const ext[4] = {"sxth", "sxtb", "uxth", "uxtb"};
        mnt(d, ext[(hw >> 6) & 3], false, NULL);
        put(d, "%s, %s", R(rd), R(rm));
        return;
    }
    if ((op & 0x70) == 0x20) {
        mnt(d, "push", false, NULL);
        reglist(d, (hw & 0xff) | ((hw & 0x100) ? 1u << 14 : 0));
        return;
    }
    if ((op & 0x70) == 0x60) {
        mnt(d, "pop", false, NULL);
        reglist(d, (hw & 0xff) | ((hw & 0x100) ? 1u << 15 : 0));
        return;
    }
    if (op == 0x33 && (hw & 0x8) == 0) {
        put(d, "cps%s\t%s%s%s", (hw & 0x10) ? "id" : "ie", (hw & 4) ? "a" : "", (hw & 2) ? "i" : "",
            (hw & 1) ? "f" : "");
        return;
    }
    if ((op & 0x78) == 0x50 && ((hw >> 6) & 3) != 2) {
        static const char *const rev[4] = {"rev", "rev16", NULL, "revsh"};
        mnt(d, rev[(hw >> 6) & 3], false, NULL);
        put(d, "%s, %s", R(rd), R(rm));
        return;
    }
    if ((op & 0x78) == 0x70) {
        put(d, "bkpt\t0x%04x", hw & 0xff);
        return;
    }
    if ((op & 0x78) == 0x78) {
        t16_it_hint(d, hw);
        return;
    }
    undefined(d, hw, 2);
}

static void t16(dis_t *d, uint16_t hw, bool in_it)
{
    unsigned rd = hw & 7, rn = (hw >> 3) & 7, rm = (hw >> 6) & 7;
    // Outside an IT block these 16-bit forms set the flags; inside one they do not.
    bool s = !in_it;
    switch (hw >> 11) {
    case 0x00:
    case 0x01:
    case 0x02: {
        unsigned type = hw >> 11, imm = (hw >> 6) & 31;
        if (type == 0 && imm == 0) {
            mnt(d, "mov", s, NULL);
            put(d, "%s, %s", R(rd), R(rn));
            return;
        }
        mnt(d, shift_names[type], s, NULL);
        put(d, "%s, %s, #%u", R(rd), R(rn), imm == 0 ? 32 : imm);
        return;
    }
    case 0x03: {
        bool sub = hw & 0x200;
        mnt(d, sub ? "sub" : "add", s, NULL);
        if (hw & 0x400)
            put(d, "%s, %s, #%u", R(rd), R(rn), rm);
        else
            put(d, "%s, %s, %s", R(rd), R(rn), R(rm));
        return;
    }
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07: {
        static const char *const ops[4] = {"mov", "cmp", "add", "sub"};
        unsigned op = (hw >> 11) & 3, imm = hw & 0xff;
        mnt(d, ops[op], op != 1 && s, NULL);
        put(d, "%s, #%u", R((hw >> 8) & 7), imm);
        note_value(d, imm);
        return;
    }
    case 0x08:
        if (!(hw & 0x400)) {
            static const char *const ops[16] = {"and", "eor", "lsl", "lsr", "asr", "adc", "sbc", "ror",
                                                "tst", "neg", "cmp", "cmn", "orr", "mul", "bic", "mvn"};
            unsigned op = (hw >> 6) & 15;
            bool compare = op == 8 || op == 10 || op == 11;
            mnt(d, ops[op], !compare && s, NULL);
            put(d, "%s, %s", R(rd), R(rn));
            return;
        } else {
            unsigned op = (hw >> 8) & 3;
            unsigned rdn = (hw & 7) | ((hw >> 4) & 8), rs = (hw >> 3) & 15;
            switch (op) {
            case 0:
                mnt(d, "add", false, NULL);
                put(d, "%s, %s", R(rdn), R(rs));
                return;
            case 1:
                mnt(d, "cmp", false, NULL);
                put(d, "%s, %s", R(rdn), R(rs));
                return;
            case 2:
                if (hw == 0x46c0) {
                    mn(d, "nop", false, NULL);
                    note(d, "(mov r8, r8)");
                    return;
                }
                mnt(d, "mov", false, NULL);
                put(d, "%s, %s", R(rdn), R(rs));
                return;
            default:
                // objdump reads BX with any should-be-zero bits set as a plain BX.
                if ((hw & 0x87) == 0x04 || (hw & 0x87) == 0x84) {
                    if (d->flags & DISASM_V6M) {
                        undefined(d, hw, 2);
                        return;
                    }
                    put(d, "%s\t", (hw & 0x80) ? "blxns" : "bxns");
                } else if ((hw & 0x80) == 0 || (hw & 7) == 0) {
                    mnt(d, (hw & 0x80) ? "blx" : "bx", false, NULL);
                } else {
                    undefined(d, hw, 2);
                    return;
                }
                put(d, "%s", R(rs));
                return;
            }
        }
    case 0x09: {
        unsigned imm = (hw & 0xff) * 4;
        uint32_t target = ((d->addr + 4) & ~3u) + imm;
        mnt(d, "ldr", false, NULL);
        put(d, "%s, [pc, #%u]", R((hw >> 8) & 7), imm);
        literal(d, target);
        note(d, "(0x%x)", target);
        return;
    }
    case 0x0a:
    case 0x0b: {
        static const char *const ops[8] = {"str", "strh", "strb", "ldrsb", "ldr", "ldrh", "ldrb", "ldrsh"};
        mnt(d, ops[(hw >> 9) & 7], false, NULL);
        put(d, "%s, [%s, %s]", R(rd), R(rn), R(rm));
        return;
    }
    case 0x0c:
    case 0x0d:
    case 0x0e:
    case 0x0f:
    case 0x10:
    case 0x11: {
        unsigned group = hw >> 11, imm = (hw >> 6) & 31;
        bool load = hw & 0x800;
        const char *name;
        if (group <= 0x0d) {
            name = load ? "ldr" : "str";
            imm *= 4;
        } else if (group <= 0x0f) {
            name = load ? "ldrb" : "strb";
        } else {
            name = load ? "ldrh" : "strh";
            imm *= 2;
        }
        mnt(d, name, false, NULL);
        put(d, "%s, [%s, #%u]", R(rd), R(rn), imm);
        note_value(d, imm);
        return;
    }
    case 0x12:
    case 0x13: {
        unsigned imm = (hw & 0xff) * 4;
        mnt(d, (hw & 0x800) ? "ldr" : "str", false, NULL);
        put(d, "%s, [sp, #%u]", R((hw >> 8) & 7), imm);
        note_value(d, imm);
        return;
    }
    case 0x14: {
        unsigned imm = (hw & 0xff) * 4;
        uint32_t target = ((d->addr + 4) & ~3u) + imm;
        mnt(d, "add", false, NULL);
        put(d, "%s, pc, #%u", R((hw >> 8) & 7), imm);
        literal(d, target);
        note(d, "(adr %s, 0x%x)", R((hw >> 8) & 7), target);
        return;
    }
    case 0x15: {
        unsigned imm = (hw & 0xff) * 4;
        mnt(d, "add", false, NULL);
        put(d, "%s, sp, #%u", R((hw >> 8) & 7), imm);
        note_value(d, imm);
        return;
    }
    case 0x16:
    case 0x17:
        t16_misc(d, hw);
        return;
    case 0x18:
    case 0x19: {
        unsigned rb = (hw >> 8) & 7, list = hw & 0xff;
        bool load = hw & 0x800;
        mnt(d, load ? "ldmia" : "stmia", false, NULL);
        bool wb = !load || !(list & (1u << rb));
        put(d, "%s%s, ", R(rb), wb ? "!" : "");
        reglist(d, list);
        return;
    }
    case 0x1a:
    case 0x1b: {
        unsigned cond = (hw >> 8) & 15;
        if (cond == 14) {
            mnt(d, "udf", false, NULL);
            put(d, "#%u", hw & 0xff);
            note_value(d, hw & 0xff);
            return;
        }
        if (cond == 15) {
            mnt(d, "svc", false, NULL);
            put(d, "%u", hw & 0xff);
            note_value(d, hw & 0xff);
            return;
        }
        int32_t off = (int32_t)(int8_t)(hw & 0xff) * 2;
        put(d, "b%s.n\t", cond_names[cond]);
        branch(d, d->addr + 4 + (uint32_t)off, DISASM_BRANCH);
        return;
    }
    case 0x1c: {
        int32_t off = ((int32_t)((uint32_t)hw << 21) >> 20);
        mnt(d, "b", false, ".n");
        branch(d, d->addr + 4 + (uint32_t)off, DISASM_BRANCH);
        return;
    }
    default:
        undefined(d, hw, 2);
        return;
    }
}

// ---- 32-bit instructions ----

static void t32_ldm_stm(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    unsigned op = (hw1 >> 7) & 3, rn = hw1 & 15;
    bool w = hw1 & 0x20, l = hw1 & 0x10;
    // objdump reads LDMIA from the pc without writeback as Armv8.1-M's CLRM.
    if (op == 0 || op == 3 || (rn == 15 && op == 1 && l && !w && !(hw2 & 0x2000))) {
        undefined(d, (uint32_t)hw1 << 16 | hw2, 4);
        return;
    }
    const char *name = op == 1 ? (l ? "ldmia" : "stmia") : (l ? "ldmdb" : "stmdb");
    mnt(d, name, false, op == 1 ? ".w" : NULL);
    put(d, "%s%s, ", R(rn), w ? "!" : "");
    reglist(d, hw2);
}

static void t32_dual_excl(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    unsigned op1 = (hw1 >> 7) & 3, op2 = (hw1 >> 4) & 3, op3 = (hw2 >> 4) & 15;
    unsigned rn = hw1 & 15, rt = hw2 >> 12, rt2 = (hw2 >> 8) & 15, rd = hw2 & 15;
    if (op1 == 0 && op2 == 0) {
        if (rt == 15 && (hw2 & 0x3f) == 0) {
            static const char *const tt[4] = {"tt", "ttt", "tta", "ttat"};
            mnt(d, tt[(hw2 >> 6) & 3], false, NULL);
            put(d, "%s, %s", R(rt2), R(rn));
            return;
        }
        mnt(d, "strex", false, NULL);
        put(d, "%s, %s, ", R(rt2), R(rt));
        excl_address(d, rn, (hw2 & 0xff) * 4);
        return;
    }
    if (op1 == 0 && op2 == 1) {
        if ((hw2 & 0xf00) != 0xf00) {
            undefined(d, insn, 4);
            return;
        }
        mnt(d, "ldrex", false, NULL);
        put(d, "%s, ", R(rt));
        excl_address(d, rn, (hw2 & 0xff) * 4);
        return;
    }
    if ((op1 & 2) || (op2 & 2)) {
        bool p = hw1 & 0x100, u = hw1 & 0x80, w = hw1 & 0x20, l = hw1 & 0x10;
        if (insn == 0xe97fe97fu) {
            put(d, "sg");
            return;
        }
        mnt(d, l ? "ldrd" : "strd", false, NULL);
        put(d, "%s, %s, ", R(rt), R(rt2));
        unsigned off = (hw2 & 0xff) * 4;
        address_imm_as(d, rn, p, u, w, off, true);
        // objdump notes the offset's size, after the address for a pc-relative one.
        if (rn == 15 && off > 32)
            note(d, "0x%x\t@ 0x%x", d->o->target, off);
        else if (rn == 15 && off == 0 && u && p)
            d->o->comment[0] = 0;
        else if (rn != 15) {
            d->o->comment[0] = 0;
            note_value(d, (int32_t)off);
        }
        return;
    }
    if (op1 == 1 && op2 == 0) {
        static const char *const st[16] = {NULL,     NULL,     NULL, NULL, "strexb", "strexh", NULL, NULL,
                                           "stlb",   "stlh",   "stl", NULL, "stlexb", "stlexh", "stlex", NULL};
        const char *name = st[op3];
        bool no_rd = op3 >= 8 && op3 < 12;
        if (!name || (hw2 & 0xf00) != 0xf00 || (no_rd && (hw2 & 15) != 15)) {
            undefined(d, insn, 4);
            return;
        }
        mnt(d, name, false, NULL);
        if (no_rd)
            put(d, "%s, [%s]", R(rt), R(rn));
        else
            put(d, "%s, %s, [%s]", R(rd), R(rt), R(rn));
        return;
    }
    if (op1 == 1 && op2 == 1) {
        if (op3 == 0 || op3 == 1) {
            if ((hw2 & 0xff00) != 0xf000) {
                undefined(d, insn, 4);
                return;
            }
            mnt(d, op3 ? "tbh" : "tbb", false, NULL);
            put(d, "[%s, %s%s]", R(rn), R(rd), op3 ? ", lsl #1" : "");
            return;
        }
        static const char *const ld[16] = {NULL,   NULL,   NULL,  NULL, "ldrexb", "ldrexh", NULL,    NULL,
                                           "ldab", "ldah", "lda", NULL, "ldaexb", "ldaexh", "ldaex", NULL};
        const char *name = ld[op3];
        if (!name || (hw2 & 0xf0f) != 0xf0f) {
            undefined(d, insn, 4);
            return;
        }
        mnt(d, name, false, NULL);
        put(d, "%s, [%s]", R(rt), R(rn));
        return;
    }
    undefined(d, insn, 4);
}

// The data-processing operations shared by the shifted-register and modified-immediate forms; the
// operand after the registers is written by the caller.
static bool t32_dp_name(dis_t *d, unsigned op, bool s, unsigned rn, unsigned rd, bool imm)
{
    switch (op) {
    case 0x0:
        if (rd == 15 && s) {
            mnt(d, "tst", false, ".w");
            put(d, "%s, ", R(rn));
            return true;
        }
        mnt(d, "and", s, ".w");
        break;
    case 0x1:
        mnt(d, "bic", s, ".w");
        break;
    case 0x2:
        if (rn == 15) {
            mnt(d, "mov", s, ".w");
            put(d, "%s, ", R(rd));
            return true;
        }
        mnt(d, "orr", s, ".w");
        break;
    case 0x3:
        if (rn == 15) {
            mnt(d, "mvn", s, ".w");
            put(d, "%s, ", R(rd));
            return true;
        }
        mnt(d, "orn", s, NULL);
        break;
    case 0x4:
        if (rd == 15 && s) {
            mnt(d, "teq", false, NULL);
            put(d, "%s, ", R(rn));
            return true;
        }
        mnt(d, "eor", s, ".w");
        break;
    case 0x8:
        if (rd == 15 && s) {
            mnt(d, "cmn", false, ".w");
            put(d, "%s, ", R(rn));
            return true;
        }
        mnt(d, "add", s, ".w");
        break;
    case 0xa:
        mnt(d, "adc", s, ".w");
        break;
    case 0xb:
        mnt(d, "sbc", s, ".w");
        break;
    case 0xd:
        if (rd == 15 && s) {
            mnt(d, "cmp", false, ".w");
            put(d, "%s, ", R(rn));
            return true;
        }
        mnt(d, "sub", s, ".w");
        break;
    case 0xe:
        mnt(d, "rsb", s, NULL);
        break;
    default:
        return false;
    }
    put(d, "%s, %s, ", R(rd), R(rn));
    return true;
}

static void t32_dp_shifted(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    unsigned op = (hw1 >> 5) & 15, rn = hw1 & 15, rd = (hw2 >> 8) & 15, rm = hw2 & 15;
    bool s = hw1 & 0x10;
    unsigned type = (hw2 >> 4) & 3, imm = ((hw2 >> 12) & 7) << 2 | ((hw2 >> 6) & 3);
    if (hw2 & 0x8000) {
        undefined(d, (uint32_t)hw1 << 16 | hw2, 4);
        return;
    }
    if (op == 6) {
        if (s) {
            undefined(d, (uint32_t)hw1 << 16 | hw2, 4);
            return;
        }
        bool tb = hw2 & 0x20;
        if (hw2 & 0x10) {
            undefined(d, (uint32_t)hw1 << 16 | hw2, 4);
            return;
        }
        mnt(d, tb ? "pkhtb" : "pkhbt", false, NULL);
        put(d, "%s, %s, %s", R(rd), R(rn), R(rm));
        if (imm || tb)
            put(d, ", %s #%u", tb ? "asr" : "lsl", tb && imm == 0 ? 32 : imm);
        return;
    }
    if (!t32_dp_name(d, op, s, rn, rd, false)) {
        undefined(d, (uint32_t)hw1 << 16 | hw2, 4);
        return;
    }
    put(d, "%s", R(rm));
    shift_imm(d, type, imm);
}

static void t32_dp_modimm(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    unsigned op = (hw1 >> 5) & 15, rn = hw1 & 15, rd = (hw2 >> 8) & 15;
    bool s = hw1 & 0x10;
    uint32_t imm12 = ((hw1 >> 10) & 1) << 11 | ((hw2 >> 12) & 7) << 8 | (hw2 & 0xff);
    if (!t32_dp_name(d, op, s, rn, rd, true)) {
        undefined(d, (uint32_t)hw1 << 16 | hw2, 4);
        return;
    }
    imm_value(d, thumb_expand_imm(imm12));
}

static void t32_plain_imm(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    unsigned op = (hw1 >> 4) & 31, rn = hw1 & 15, rd = (hw2 >> 8) & 15;
    unsigned imm12 = ((hw1 >> 10) & 1) << 11 | ((hw2 >> 12) & 7) << 8 | (hw2 & 0xff);
    unsigned imm5 = ((hw2 >> 12) & 7) << 2 | ((hw2 >> 6) & 3);
    if (op >= 0x10 && ((hw1 & 0x400) || (hw2 & 0x20))) {
        undefined(d, insn, 4);
        return;
    }
    switch (op) {
    case 0x00:
    case 0x0a: {
        bool sub = op == 0x0a;
        if (rn == 15) {
            uint32_t target = ((d->addr + 4) & ~3u) + (sub ? -imm12 : imm12);
            mnt(d, sub ? "subw" : "addw", false, NULL);
            put(d, "%s, pc, #%u", R(rd), imm12);
            literal(d, target);
            note_value(d, imm12);
            return;
        }
        mnt(d, sub ? "subw" : "addw", false, NULL);
        put(d, "%s, %s, #%u", R(rd), R(rn), imm12);
        note_value(d, imm12);
        return;
    }
    case 0x04:
    case 0x0c: {
        unsigned imm16 = (hw1 & 15) << 12 | imm12;
        mnt(d, op == 0x04 ? "movw" : "movt", false, NULL);
        put(d, "%s, #%u", R(rd), imm16);
        note_value(d, imm16);
        return;
    }
    case 0x10:
    case 0x12:
    case 0x18:
    case 0x1a: {
        bool sign = op < 0x18, sh = op & 2;
        unsigned sat = hw2 & 31;
        if (sh && imm5 == 0) {
            mnt(d, sign ? "ssat16" : "usat16", false, NULL);
            put(d, "%s, #%u, %s", R(rd), sat + sign, R(rn));
            return;
        }
        mnt(d, sign ? "ssat" : "usat", false, NULL);
        put(d, "%s, #%u, %s", R(rd), sat + sign, R(rn));
        if (sh || imm5)
            put(d, ", %s #%u", sh ? "asr" : "lsl", imm5);
        return;
    }
    case 0x14:
    case 0x1c:
        mnt(d, op == 0x14 ? "sbfx" : "ubfx", false, NULL);
        put(d, "%s, %s, #%u, #%u", R(rd), R(rn), imm5, (hw2 & 31) + 1);
        return;
    case 0x16: {
        unsigned msb = hw2 & 31;
        if (msb < imm5) {
            undefined(d, insn, 4);
            return;
        }
        if (rn == 15) {
            mnt(d, "bfc", false, NULL);
            put(d, "%s, #%u, #%u", R(rd), imm5, msb + 1 - imm5);
        } else {
            mnt(d, "bfi", false, NULL);
            put(d, "%s, %s, #%u, #%u", R(rd), R(rn), imm5, msb + 1 - imm5);
        }
        return;
    }
    default:
        undefined(d, insn, 4);
        return;
    }
}

static const char *special_reg(unsigned sysm)
{
    switch (sysm) {
    case 0x00: return "APSR";
    case 0x01: return "IAPSR";
    case 0x02: return "EAPSR";
    case 0x03: return "PSR";
    case 0x05: return "IPSR";
    case 0x06: return "EPSR";
    case 0x07: return "IEPSR";
    case 0x08: return "MSP";
    case 0x09: return "PSP";
    case 0x0a: return "MSPLIM";
    case 0x0b: return "PSPLIM";
    case 0x10: return "PRIMASK";
    case 0x11: return "BASEPRI";
    case 0x12: return "BASEPRI_MAX";
    case 0x13: return "FAULTMASK";
    case 0x14: return "CONTROL";
    case 0x88: return "MSP_NS";
    case 0x89: return "PSP_NS";
    case 0x8a: return "MSPLIM_NS";
    case 0x8b: return "PSPLIM_NS";
    case 0x90: return "PRIMASK_NS";
    case 0x91: return "BASEPRI_NS";
    case 0x93: return "FAULTMASK_NS";
    case 0x94: return "CONTROL_NS";
    case 0x98: return "SP_NS";
    default: return NULL;
    }
}

static void t32_branch_misc(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    bool v6m = d->flags & DISASM_V6M;
    unsigned op1 = (hw2 >> 12) & 7, op = (hw1 >> 4) & 0x7f;
    unsigned s = (hw1 >> 10) & 1, j1 = (hw2 >> 13) & 1, j2 = (hw2 >> 11) & 1;
    if (op1 & 1) {
        // B.W or BL: the 24-bit offset's top bits are I1 = !(J1 ^ S), I2 = !(J2 ^ S).
        if (v6m && !(op1 & 4)) {
            undefined(d, insn, 4);
            return;
        }
        if ((op1 & 4) == 0 || (op1 & 5) == 5) {
            uint32_t i1 = !(j1 ^ s), i2 = !(j2 ^ s);
            uint32_t off = s << 24 | i1 << 23 | i2 << 22 | (uint32_t)(hw1 & 0x3ff) << 12 | (uint32_t)(hw2 & 0x7ff) << 1;
            int32_t soff = (int32_t)(off << 7) >> 7;
            if (op1 & 4) {
                mnt(d, "bl", false, NULL);
                branch(d, d->addr + 4 + (uint32_t)soff, DISASM_CALL);
            } else {
                mnt(d, "b", false, ".w");
                branch(d, d->addr + 4 + (uint32_t)soff, DISASM_BRANCH);
            }
            return;
        }
    }
    if (op1 == 0 || op1 == 2) {
        if (op1 == 2 && op == 0x7f) {
            mnt(d, "udf", false, ".w");
            put(d, "#%u", (hw1 & 15) << 12 | (hw2 & 0xfff));
            note_value(d, (hw1 & 15) << 12 | (hw2 & 0xfff));
            return;
        }
        if ((op1 & 5) == 0 && (op & 0x38) != 0x38) {
            if (v6m) {
                undefined(d, insn, 4);
                return;
            }
            unsigned cond = (hw1 >> 6) & 15;
            uint32_t off = s << 20 | j2 << 19 | j1 << 18 | (uint32_t)(hw1 & 0x3f) << 12 | (uint32_t)(hw2 & 0x7ff) << 1;
            int32_t soff = (int32_t)(off << 11) >> 11;
            put(d, "b%s.w\t", cond_names[cond]);
            branch(d, d->addr + 4 + (uint32_t)soff, DISASM_BRANCH);
            return;
        }
        if (op1 == 0 && (op & 0x7e) == 0x38) {
            const char *name = special_reg(hw2 & 0xff);
            unsigned mask = (hw2 >> 10) & 3;
            if (!name || ((hw1 & 0x10) && (hw2 & 0xff) == 0)) {
                undefined(d, insn, 4);
                return;
            }
            // objdump names APSR here CPSR, the A-profile register; the M-profile name is kept.
            mnt(d, "msr", false, NULL);
            if ((hw2 & 0xff) == 0) {
                static const char *const masks[4] = {"", "_g", "_nzcvq", "_nzcvqg"};
                put(d, "%s%s, %s", name, masks[mask], R(hw1));
            } else {
                put(d, "%s, %s", name, R(hw1));
            }
            return;
        }
        if (op1 == 0 && op == 0x3a && !v6m) {
            if ((hw2 & 0x700) || (hw1 & 15) != 15) {
                undefined(d, insn, 4);
                return;
            }
            static const char *const hints[5] = {"nop", "yield", "wfe", "wfi", "sev"};
            unsigned h = hw2 & 0xff;
            if (h < 5) {
                mn(d, hints[h], false, ".w");
            } else if (h >= 0xf0) {
                mnt(d, "dbg", false, NULL);
                put(d, "#%u", h & 15);
            } else {
                mnt(d, "nop", false, ".w");
                put(d, "{%u}", h);
            }
            return;
        }
        // objdump checks the barriers' should-be-one bits only for Armv6-M.
        if (op1 == 0 && op == 0x3b && (hw1 & 15) == 15 && (!v6m || (hw2 & 0xf00) == 0xf00)) {
            unsigned opt = hw2 & 15;
            switch ((hw2 >> 4) & 15) {
            case 2:
                if (v6m)
                    break;
                mn(d, "clrex", false, NULL);
                return;
            case 4:
            case 5: {
                static const char *const opts[16] = {"#0", "oshld", "oshst", "osh", "#4",  "nshld", "nshst", "nsh",
                                                     "#8", "ishld", "ishst", "ish", "#12", "ld",    "st",    "sy"};
                mnt(d, (hw2 & 0x10) ? "dmb" : "dsb", false, NULL);
                put(d, "%s", opts[opt]);
                return;
            }
            case 6:
                mnt(d, "isb", false, NULL);
                if (opt == 15)
                    put(d, "sy");
                else
                    put(d, "#%u", opt);
                return;
            }
            undefined(d, insn, 4);
            return;
        }
        if (op1 == 0 && (op & 0x7e) == 0x3e) {
            const char *name = special_reg(hw2 & 0xff);
            if (!name || ((hw1 & 15) != 15 && (hw2 & 0xff) == 0)) {
                undefined(d, insn, 4);
                return;
            }
            mnt(d, "mrs", false, NULL);
            put(d, "%s, %s", R(hw2 >> 8), name);
            return;
        }
    }
    undefined(d, insn, 4);
}

static void t32_store(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    unsigned size = (hw1 >> 5) & 3, rn = hw1 & 15, rt = hw2 >> 12;
    static const char *const names[3] = {"strb", "strh", "str"};
    if (size == 3 || rn == 15) {
        undefined(d, insn, 4);
        return;
    }
    if (hw1 & 0x80) {
        mnt(d, names[size], false, ".w");
        put(d, "%s, ", R(rt));
        address_imm(d, rn, true, true, false, hw2 & 0xfff);
        return;
    }
    if ((hw2 & 0xf00) == 0) {
        unsigned sh = (hw2 >> 4) & 3;
        mnt(d, names[size], false, ".w");
        put(d, "%s, [%s, %s", R(rt), R(rn), R(hw2));
        if (sh)
            put(d, ", lsl #%u", sh);
        put(d, "]");
        return;
    }
    if (hw2 & 0x800) {
        bool p = hw2 & 0x400, u = hw2 & 0x200, w = hw2 & 0x100;
        if (!p && !w) {
            undefined(d, insn, 4);
            return;
        }
        if (p && u && !w) {
            static const char *const t[3] = {"strbt", "strht", "strt"};
            mnt(d, t[size], false, NULL);
            put(d, "%s, ", R(rt));
        } else {
            mnt(d, names[size], false, ".w");
            put(d, "%s, ", R(rt));
        }
        address_imm(d, rn, p, u, w, hw2 & 0xff);
        // objdump gives no note for the 8-bit offset forms.
        d->o->comment[0] = 0;
        return;
    }
    undefined(d, insn, 4);
}

// Loads of bytes, halfwords and words, with the preload hints in the byte and halfword spaces.
static void t32_load(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    unsigned size = (hw1 >> 5) & 3, rn = hw1 & 15, rt = hw2 >> 12;
    bool sign = hw1 & 0x100, up = hw1 & 0x80;
    if (size == 3 || (size == 2 && sign)) {
        undefined(d, insn, 4);
        return;
    }
    static const char *const names[2][3] = {{"ldrb", "ldrh", "ldr"}, {"ldrsb", "ldrsh", NULL}};
    static const char *const tnames[2][3] = {{"ldrbt", "ldrht", "ldrt"}, {"ldrsbt", "ldrsht", NULL}};
    const char *name = names[sign][size];
    // Loads of bytes and unsigned halfwords to the pc are preload hints; objdump reads LDRSH to the
    // pc as a load.
    bool is_hint = rt == 15 && size < 2 && !(sign && size == 1);
    const char *hint = size == 0 ? (sign ? "pli" : "pld") : "pldw";
    if (rn == 15) {
        unsigned imm = hw2 & 0xfff;
        uint32_t target = ((d->addr + 4) & ~3u) + (up ? imm : -imm);
        if (is_hint) {
            mnt(d, hint, false, NULL);
        } else {
            mnt(d, name, false, ".w");
            put(d, "%s, ", R(rt));
        }
        if (imm)
            put(d, "[pc, #%s%u]", up ? "" : "-", imm);
        else
            put(d, "[pc]");
        literal(d, target);
        note(d, "0x%x", target);
        return;
    }
    if (up) {
        if (is_hint) {
            mnt(d, hint, false, NULL);
        } else {
            mnt(d, name, false, ".w");
            put(d, "%s, ", R(rt));
        }
        address_imm(d, rn, true, true, false, hw2 & 0xfff);
        return;
    }
    if ((hw2 & 0xf00) == 0) {
        unsigned sh = (hw2 >> 4) & 3;
        if (is_hint) {
            mnt(d, hint, false, NULL);
            put(d, "[%s, %s", R(rn), R(hw2));
        } else {
            mnt(d, name, false, ".w");
            put(d, "%s, [%s, %s", R(rt), R(rn), R(hw2));
        }
        if (sh)
            put(d, ", lsl #%u", sh);
        put(d, "]");
        return;
    }
    if (hw2 & 0x800) {
        bool p = hw2 & 0x400, u = hw2 & 0x200, w = hw2 & 0x100;
        unsigned imm = hw2 & 0xff;
        if (!p && !w) {
            undefined(d, insn, 4);
            return;
        }
        if (is_hint) {
            mnt(d, hint, false, NULL);
        } else if (p && u && !w) {
            mnt(d, tnames[sign][size], false, NULL);
            put(d, "%s, ", R(rt));
        } else {
            mnt(d, name, false, ".w");
            put(d, "%s, ", R(rt));
        }
        address_imm(d, rn, p, u, w, imm);
        d->o->comment[0] = 0;
        return;
    }
    undefined(d, insn, 4);
}

static void t32_dp_reg(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    unsigned op1 = (hw1 >> 4) & 15, op2 = (hw2 >> 4) & 15;
    unsigned rn = hw1 & 15, rd = (hw2 >> 8) & 15, rm = hw2 & 15;
    if ((hw2 & 0xf000) != 0xf000) {
        undefined(d, insn, 4);
        return;
    }
    if ((op1 & 8) == 0 && op2 == 0) {
        mnt(d, shift_names[op1 >> 1], op1 & 1, ".w");
        put(d, "%s, %s, %s", R(rd), R(rn), R(rm));
        return;
    }
    if ((op1 & 8) == 0 && (op2 & 8)) {
        static const char *const ext[6] = {"sxth", "uxth", "sxtb16", "uxtb16", "sxtb", "uxtb"};
        static const char *const exta[6] = {"sxtah", "uxtah", "sxtab16", "uxtab16", "sxtab", "uxtab"};
        unsigned rot = (hw2 >> 4) & 3;
        if (op1 > 5 || (op2 & 4)) {
            undefined(d, insn, 4);
            return;
        }
        if (rn == 15) {
            bool narrow = op1 == 0 || op1 == 1 || op1 == 4 || op1 == 5;
            mnt(d, ext[op1], false, narrow ? ".w" : NULL);
            put(d, "%s, %s", R(rd), R(rm));
        } else {
            mnt(d, exta[op1], false, NULL);
            put(d, "%s, %s, %s", R(rd), R(rn), R(rm));
        }
        if (rot)
            put(d, ", ror #%u", rot * 8);
        return;
    }
    if ((op1 & 8) && (op2 & 8) == 0) {
        static const char *const prefix[8] = {"s", "q", "sh", NULL, "u", "uq", "uh", NULL};
        static const char *const ops[8] = {"add8", "add16", "asx", NULL, "sub8", "sub16", "sax", NULL};
        const char *pre = prefix[op2 & 7], *o = ops[op1 & 7];
        if (!pre || !o) {
            undefined(d, insn, 4);
            return;
        }
        char name[16];
        snprintf(name, sizeof name, "%s%s", pre, o);
        mnt(d, name, false, NULL);
        put(d, "%s, %s, %s", R(rd), R(rn), R(rm));
        return;
    }
    if ((op1 & 0xc) == 8 && (op2 & 0xc) == 8) {
        unsigned a = op1 & 3, b = op2 & 3;
        if (a == 0) {
            static const char *const q[4] = {"qadd", "qdadd", "qsub", "qdsub"};
            mnt(d, q[b], false, NULL);
            put(d, "%s, %s, %s", R(rd), R(rm), R(rn));
            return;
        }
        if (a == 1) {
            // The source register is encoded twice; objdump shows the copy in the first halfword.
            static const char *const r[4] = {"rev", "rev16", "rbit", "revsh"};
            mnt(d, r[b], false, b == 2 ? NULL : ".w");
            put(d, "%s, %s", R(rd), R(rn));
            return;
        }
        if (a == 2 && b == 0) {
            mnt(d, "sel", false, NULL);
            put(d, "%s, %s, %s", R(rd), R(rn), R(rm));
            return;
        }
        if (a == 3 && b == 0) {
            mnt(d, "clz", false, NULL);
            put(d, "%s, %s", R(rd), R(rn));
            return;
        }
    }
    undefined(d, insn, 4);
}

static void t32_mul(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    unsigned op1 = (hw1 >> 4) & 7, op2 = (hw2 >> 4) & 3;
    unsigned rn = hw1 & 15, ra = hw2 >> 12, rd = (hw2 >> 8) & 15, rm = hw2 & 15;
    bool acc = ra != 15;
    char name[16];
    if (hw2 & 0xc0)
        goto undef;
    switch (op1) {
    case 0:
        if (op2 == 0)
            snprintf(name, sizeof name, acc ? "mla" : "mul");
        else if (op2 == 1)
            snprintf(name, sizeof name, "mls"), acc = true;
        else
            goto undef;
        break;
    case 1:
        snprintf(name, sizeof name, "%s%c%c", acc ? "smla" : "smul", (hw2 & 0x20) ? 't' : 'b',
                 (hw2 & 0x10) ? 't' : 'b');
        break;
    case 2:
    case 4:
        if (op2 & 2)
            goto undef;
        snprintf(name, sizeof name, "%s%s%s", acc ? "sml" : "smu", op1 == 2 ? "ad" : "sd", (hw2 & 0x10) ? "x" : "");
        break;
    case 3:
        if (op2 & 2)
            goto undef;
        snprintf(name, sizeof name, "%s%c", acc ? "smlaw" : "smulw", (hw2 & 0x10) ? 't' : 'b');
        break;
    case 5:
        if (op2 & 2)
            goto undef;
        if (rd == 15)
            goto undef;
        snprintf(name, sizeof name, "%s%s", acc ? "smmla" : "smmul", (hw2 & 0x10) ? "r" : "");
        break;
    case 6:
        if (op2 & 2)
            goto undef;
        // Armv8.1-M took these unpredictable forms for pointer authentication.
        if (ra == 15 && !(hw2 & 0x10))
            goto undef;
        snprintf(name, sizeof name, "smmls%s", (hw2 & 0x10) ? "r" : "");
        acc = true;
        break;
    case 7:
        if (op2 != 0)
            goto undef;
        snprintf(name, sizeof name, acc ? "usada8" : "usad8");
        break;
    }
    mnt(d, name, false, op1 == 0 && !acc ? ".w" : NULL);
    put(d, "%s, %s, %s", R(rd), R(rn), R(rm));
    if (acc)
        put(d, ", %s", R(ra));
    return;
undef:
    undefined(d, insn, 4);
}

static void t32_long_mul(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    unsigned op1 = (hw1 >> 4) & 7, op2 = (hw2 >> 4) & 15;
    unsigned rn = hw1 & 15, lo = hw2 >> 12, hi = (hw2 >> 8) & 15, rm = hw2 & 15;
    const char *name = NULL;
    char buf[16];
    if ((op1 == 1 || op1 == 3) && op2 == 15 && (hw2 & 0xf000) != 0xf000) {
        undefined(d, insn, 4);
        return;
    }
    if (op1 == 1 && op2 == 15) {
        mnt(d, "sdiv", false, NULL);
        put(d, "%s, %s, %s", R(hi), R(rn), R(rm));
        return;
    }
    if (op1 == 3 && op2 == 15) {
        mnt(d, "udiv", false, NULL);
        put(d, "%s, %s, %s", R(hi), R(rn), R(rm));
        return;
    }
    if (op1 == 0 && op2 == 0)
        name = "smull";
    else if (op1 == 2 && op2 == 0)
        name = "umull";
    else if (op1 == 4 && op2 == 0)
        name = "smlal";
    else if (op1 == 4 && (op2 & 0xc) == 8)
        snprintf(buf, sizeof buf, "smlal%c%c", (op2 & 2) ? 't' : 'b', (op2 & 1) ? 't' : 'b'), name = buf;
    else if (op1 == 4 && (op2 & 0xe) == 0xc)
        snprintf(buf, sizeof buf, "smlald%s", (op2 & 1) ? "x" : ""), name = buf;
    else if (op1 == 5 && (op2 & 0xe) == 0xc)
        snprintf(buf, sizeof buf, "smlsld%s", (op2 & 1) ? "x" : ""), name = buf;
    else if (op1 == 6 && op2 == 0)
        name = "umlal";
    else if (op1 == 6 && op2 == 6)
        name = "umaal";
    if (!name) {
        undefined(d, insn, 4);
        return;
    }
    mnt(d, name, false, NULL);
    put(d, "%s, %s, %s, %s", R(lo), R(hi), R(rn), R(rm));
}

// ---- floating point ----

static void sreg(dis_t *d, unsigned v, unsigned bit, bool dbl)
{
    if (dbl)
        put(d, "d%u", bit << 4 | v);
    else
        put(d, "s%u", v << 1 | bit);
}

// Vd, Vn and Vm with their extra bits, for single or double precision.
#define FP_D(hw1, hw2) ((hw2) >> 12), (((hw1) >> 6) & 1)
#define FP_N(hw1, hw2) ((hw1) & 15), (((hw2) >> 7) & 1)
#define FP_M(hw1, hw2) ((hw2) & 15), (((hw2) >> 5) & 1)

static float vfp_expand_imm(unsigned imm8)
{
    uint32_t sign = imm8 >> 7, b6 = (imm8 >> 6) & 1;
    uint32_t exp = (b6 ? 0x7c : 0x80) | ((imm8 >> 4) & 3);
    uint32_t bits = sign << 31 | exp << 23 | (imm8 & 15) << 19;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

static void fp_dp(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    bool dbl = hw2 & 0x100;
    const char *t = dbl ? ".f64" : ".f32";
    unsigned opc1 = ((hw1 >> 5) & 4) | ((hw1 >> 4) & 3), opc2 = hw1 & 15, opc3 = (hw2 >> 6) & 3;
    bool op = hw2 & 0x40;
    if (opc1 != 7) {
        static const char *const names[7][2] = {{"vmla", "vmls"},   {"vnmls", "vnmla"}, {"vmul", "vnmul"},
                                                {"vadd", "vsub"},   {"vdiv", NULL},     {"vfnms", "vfnma"},
                                                {"vfma", "vfms"}};
        const char *name = names[opc1][op];
        if (!name) {
            undefined(d, insn, 4);
            return;
        }
        mnt(d, name, false, t);
        sreg(d, FP_D(hw1, hw2), dbl);
        put(d, ", ");
        sreg(d, FP_N(hw1, hw2), dbl);
        put(d, ", ");
        sreg(d, FP_M(hw1, hw2), dbl);
        return;
    }
    if ((opc3 & 1) == 0) {
        unsigned imm8 = (hw1 & 15) << 4 | (hw2 & 15);
        if (hw2 & 0xa0) {
            undefined(d, insn, 4);
            return;
        }
        mnt(d, "vmov", false, t);
        sreg(d, FP_D(hw1, hw2), dbl);
        float f = vfp_expand_imm(imm8);
        uint32_t bits;
        memcpy(&bits, &f, 4);
        double frac = (f < 0 ? -f : f) - (int)(f < 0 ? -f : f);
        int digits = frac * 2 == (int)(frac * 2) ? 1 : frac * 8 == (int)(frac * 8) ? 3 : 7;
        put(d, ", #%u", imm8);
        note(d, "0x%08x % .*f", bits, digits, (double)f);
        return;
    }
    op = hw2 & 0x80;
    const char *name = NULL;
    char type[16] = "";
    enum { DM, DZ, DM_FIXED } form = DM;
    bool dst_dbl = dbl, src_dbl = dbl;
    switch (opc2) {
    case 0: name = op ? "vabs" : "vmov"; snprintf(type, sizeof type, "%s", t); break;
    case 1: name = op ? "vsqrt" : "vneg"; snprintf(type, sizeof type, "%s", t); break;
    case 2:
    case 3:
        name = op ? "vcvtt" : "vcvtb";
        if (opc2 == 2) {
            snprintf(type, sizeof type, "%s.f16", t);
            src_dbl = false;
        } else {
            snprintf(type, sizeof type, ".f16%s", t);
            dst_dbl = false;
        }
        break;
    case 4:
    case 5:
        name = op ? "vcmpe" : "vcmp";
        snprintf(type, sizeof type, "%s", t);
        if (opc2 == 5) {
            if (hw2 & 0x20) {
                undefined(d, insn, 4);
                return;
            }
            form = DZ;
        }
        break;
    case 6: name = op ? "vrintz" : "vrintr"; snprintf(type, sizeof type, "%s", t); break;
    case 7:
        if (!op) {
            name = "vrintx";
            snprintf(type, sizeof type, "%s", t);
        } else {
            name = "vcvt";
            snprintf(type, sizeof type, "%s", dbl ? ".f32.f64" : ".f64.f32");
            dst_dbl = !dbl;
        }
        break;
    case 8:
        name = "vcvt";
        snprintf(type, sizeof type, "%s.%c32", t, op ? 's' : 'u');
        src_dbl = false;
        break;
    case 10:
    case 11:
    case 14:
    case 15: {
        bool to_fixed = opc2 & 4, u = opc2 & 1, sx = op;
        name = "vcvt";
        if (to_fixed)
            snprintf(type, sizeof type, ".%c%d%s", u ? 'u' : 's', sx ? 32 : 16, t);
        else
            snprintf(type, sizeof type, "%s.%c%d", t, u ? 'u' : 's', sx ? 32 : 16);
        form = DM_FIXED;
        break;
    }
    case 12:
    case 13:
        name = op ? "vcvt" : "vcvtr";
        snprintf(type, sizeof type, ".%c32%s", (opc2 & 1) ? 's' : 'u', t);
        dst_dbl = false;
        break;
    default:
        undefined(d, insn, 4);
        return;
    }
    mnt(d, name, false, type);
    if (form == DM_FIXED) {
        unsigned size = op ? 32 : 16;
        unsigned imm = (hw2 & 15) << 1 | ((hw2 >> 5) & 1);
        sreg(d, FP_D(hw1, hw2), dbl);
        put(d, ", ");
        sreg(d, FP_D(hw1, hw2), dbl);
        put(d, ", #%d", (int)size - (int)imm);
        return;
    }
    sreg(d, FP_D(hw1, hw2), dst_dbl);
    if (form == DZ) {
        put(d, ", #0.0");
        return;
    }
    put(d, ", ");
    sreg(d, FP_M(hw1, hw2), src_dbl);
}

static void fp_v8(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    bool dbl = hw2 & 0x100;
    const char *t = dbl ? ".f64" : ".f32";
    if ((hw1 & 0x80) == 0) {
        static const char *const cc[4] = {"eq", "vs", "ge", "gt"};
        if (hw2 & 0x40) {
            undefined(d, insn, 4);
            return;
        }
        char name[16];
        snprintf(name, sizeof name, "vsel%s", cc[(hw1 >> 4) & 3]);
        mnt(d, name, false, t);
    } else if ((hw1 & 0x30) == 0) {
        mnt(d, (hw2 & 0x40) ? "vminnm" : "vmaxnm", false, t);
    } else if ((hw1 & 0x3c) == 0x38 && (hw2 & 0xc0) == 0x40) {
        static const char *const rm[4] = {"a", "n", "p", "m"};
        char name[16];
        snprintf(name, sizeof name, "vrint%s", rm[hw1 & 3]);
        mnt(d, name, false, t);
        sreg(d, FP_D(hw1, hw2), dbl);
        put(d, ", ");
        sreg(d, FP_M(hw1, hw2), dbl);
        return;
    } else if ((hw1 & 0x3c) == 0x3c && (hw2 & 0x40)) {
        static const char *const rm[4] = {"a", "n", "p", "m"};
        char name[16], type[16];
        snprintf(name, sizeof name, "vcvt%s", rm[hw1 & 3]);
        snprintf(type, sizeof type, ".%c32%s", (hw2 & 0x80) ? 's' : 'u', t);
        mnt(d, name, false, type);
        sreg(d, FP_D(hw1, hw2), false);
        put(d, ", ");
        sreg(d, FP_M(hw1, hw2), dbl);
        return;
    } else {
        undefined(d, insn, 4);
        return;
    }
    sreg(d, FP_D(hw1, hw2), dbl);
    put(d, ", ");
    sreg(d, FP_N(hw1, hw2), dbl);
    put(d, ", ");
    sreg(d, FP_M(hw1, hw2), dbl);
}

static void fp_transfer(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    unsigned a = (hw1 >> 5) & 7, rt = hw2 >> 12;
    bool l = hw1 & 0x10, c = hw2 & 0x100;
    if (!c && a == 0 && (hw2 & 0x6f) == 0) {
        mnt(d, "vmov", false, NULL);
        if (l) {
            put(d, "%s, ", R(rt));
            sreg(d, FP_N(hw1, hw2), false);
        } else {
            sreg(d, FP_N(hw1, hw2), false);
            put(d, ", %s", R(rt));
        }
        return;
    }
    if (!c && a == 7 && (hw2 & 0xef) == 0) {
        unsigned reg = hw1 & 15;
        static const char *const fpregs[16] = {"fpsid", "fpscr", NULL, NULL, NULL, "mvfr2", "mvfr1", "mvfr0",
                                               "fpexc", "fpinst", "fpinst2", NULL, NULL, NULL, NULL, NULL};
        const char *name = fpregs[reg];
        if (!name) {
            undefined(d, insn, 4);
            return;
        }
        if (l) {
            mnt(d, "vmrs", false, NULL);
            if (rt == 15 && reg == 1)
                put(d, "APSR_nzcv, %s", name);
            else
                put(d, "%s, %s", R(rt), name);
        } else {
            mnt(d, "vmsr", false, NULL);
            put(d, "%s, %s", name, R(rt));
        }
        return;
    }
    // The sign bit of a scalar read is ignored for 32 bits, as objdump does.
    if (c && (a & 2) == 0 && (l || (a & 4) == 0) && (hw2 & 0x60) == 0) {
        unsigned dreg = ((hw2 >> 7) & 1) << 4 | (hw1 & 15), x = (hw1 >> 5) & 1;
        mnt(d, "vmov", false, ".32");
        if (l)
            put(d, "%s, d%u[%u]", R(rt), dreg, x);
        else
            put(d, "d%u[%u], %s", dreg, x, R(rt));
        return;
    }
    undefined(d, insn, 4);
}

static void fp_regs(dis_t *d, unsigned first, unsigned count, bool dbl)
{
    char p = dbl ? 'd' : 's';
    if (count == 1)
        put(d, "{%c%u}", p, first);
    else
        put(d, "{%c%u-%c%d}", p, first, p, (int)first + (int)count - 1);
}

static void fp_load_store(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    bool p = hw1 & 0x100, u = hw1 & 0x80, w = hw1 & 0x20, l = hw1 & 0x10;
    bool dbl = hw2 & 0x100;
    unsigned rn = hw1 & 15, imm8 = hw2 & 0xff;
    unsigned first = dbl ? ((hw1 >> 6) & 1) << 4 | (hw2 >> 12) : (hw2 >> 12) << 1 | ((hw1 >> 6) & 1);
    if (!p && !u && !w) {
        // 64-bit transfers between two core registers and two single or one double register
        if (!(hw1 & 0x40) || (hw2 & 0xd0) != 0x10) {
            undefined(d, insn, 4);
            return;
        }
        unsigned rt = hw2 >> 12, rt2 = hw1 & 15, m = hw2 & 15, mbit = (hw2 >> 5) & 1;
        mnt(d, "vmov", false, NULL);
        if (dbl) {
            if (l)
                put(d, "%s, %s, d%u", R(rt), R(rt2), mbit << 4 | m);
            else
                put(d, "d%u, %s, %s", mbit << 4 | m, R(rt), R(rt2));
        } else {
            unsigned s = m << 1 | mbit;
            if (l)
                put(d, "%s, %s, s%u, s%u", R(rt), R(rt2), s, s + 1);
            else
                put(d, "s%u, s%u, %s, %s", s, s + 1, R(rt), R(rt2));
        }
        return;
    }
    if (!p && !u && w) {
        if ((hw1 & 0x40) || hw2 != 0x0a00) {
            undefined(d, insn, 4);
            return;
        }
        mnt(d, l ? "vlldm" : "vlstm", false, NULL);
        put(d, "%s", R(rn));
        return;
    }
    if (p && !w) {
        mnt(d, l ? "vldr" : "vstr", false, NULL);
        sreg(d, dbl ? hw2 >> 12 : hw2 >> 12, (hw1 >> 6) & 1, dbl);
        put(d, ", ");
        address_imm_as(d, rn, true, u, false, imm8 * 4, true);
        if (rn == 15)
            note(d, "0x%x", d->o->target);
        return;
    }
    if (p && u) {
        undefined(d, insn, 4);
        return;
    }
    bool fmx = dbl && (imm8 & 1);
    unsigned count = dbl ? imm8 / 2 : imm8;
    if (rn == 13 && w && ((!p && u && l) || (p && !u && !l)) && !fmx) {
        mnt(d, l ? "vpop" : "vpush", false, NULL);
        fp_regs(d, first, count, dbl);
        return;
    }
    char name[16];
    if (fmx)
        note(d, "Deprecated");
    if (fmx)
        snprintf(name, sizeof name, "f%sm%sx", l ? "ld" : "st", p ? "db" : "ia");
    else
        snprintf(name, sizeof name, "v%sm%s", l ? "ld" : "st", p ? "db" : "ia");
    mnt(d, name, false, NULL);
    put(d, "%s%s, ", R(rn), w ? "!" : "");
    fp_regs(d, first, count, dbl);
}

// Coprocessor instructions for any coprocessor but the floating-point unit's, written as objdump
// writes them for a coprocessor it has no other name for.
static void coproc(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    bool two = hw1 & 0x1000;
    unsigned op1 = (hw1 >> 4) & 0x3f, cp = (hw2 >> 8) & 15;
    const char *suffix = two ? "2" : "";
    char name[16];
    if ((op1 & 0x3e) == 0) {
        undefined(d, insn, 4);
        return;
    }
    if ((op1 & 0x3e) == 0x04) {
        snprintf(name, sizeof name, "%s%s", (op1 & 1) ? "mrrc" : "mcrr", suffix);
        mnt(d, name, false, NULL);
        put(d, "%u, %u, %s, %s, cr%u", cp, (hw2 >> 4) & 15, R(hw2 >> 12), R(hw1), hw2 & 15);
        return;
    }
    if ((op1 & 0x20) == 0) {
        bool p = hw1 & 0x100, u = hw1 & 0x80, n = hw1 & 0x40, w = hw1 & 0x20, l = hw1 & 0x10;
        unsigned rn = hw1 & 15, imm8 = hw2 & 0xff;
        snprintf(name, sizeof name, "%s%s%s", l ? "ldc" : "stc", suffix, n ? "l" : "");
        mnt(d, name, false, NULL);
        put(d, "%u, cr%u, ", cp, hw2 >> 12);
        if (!p && !w) {
            if (!u) {
                undefined(d, insn, 4);
                return;
            }
            put(d, "[%s], {%u}", R(rn), imm8);
            note_value(d, imm8);
            return;
        }
        unsigned off = imm8 * 4;
        const char *sign = u ? "" : "-";
        // A zero offset is written without the writeback mark, and as a bare register when added.
        if (off == 0 && u)
            put(d, "[%s]", R(rn));
        else if (p)
            put(d, "[%s, #%s%u]%s", R(rn), sign, off, w && off ? "!" : "");
        else
            put(d, "[%s], #%s%u", R(rn), sign, off);
        if (rn == 15) {
            uint32_t target = ((d->addr + 4) & ~3u) + (u ? off : -off);
            literal(d, target);
            note(d, "0x%x", target);
        } else {
            note_value(d, u ? (int32_t)off : -(int32_t)off);
        }
        return;
    }
    if ((op1 & 0x30) == 0x20) {
        if (hw2 & 0x10) {
            snprintf(name, sizeof name, "%s%s", (op1 & 1) ? "mrc" : "mcr", suffix);
            mnt(d, name, false, NULL);
            unsigned rt = hw2 >> 12;
            put(d, "%u, %u, %s, cr%u, cr%u, {%u}", cp, (hw1 >> 5) & 7,
                rt == 15 && (op1 & 1) && !two ? "APSR_nzcv" : R(rt), hw1 & 15, hw2 & 15, (hw2 >> 5) & 7);
        } else {
            snprintf(name, sizeof name, "cdp%s", suffix);
            mnt(d, name, false, NULL);
            put(d, "%u, %u, cr%u, cr%u, cr%u, {%u}", cp, (hw1 >> 4) & 15, hw2 >> 12, hw1 & 15, hw2 & 15,
                (hw2 >> 5) & 7);
        }
        return;
    }
    undefined(d, insn, 4);
}

static void t32_coproc_fp(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    unsigned cp = (hw2 >> 8) & 15, op1 = (hw1 >> 4) & 0x3f;
    bool two = hw1 & 0x1000;
    if ((op1 & 0x30) == 0x30) {
        undefined(d, insn, 4);
        return;
    }
    if ((cp & 0xe) != 0xa) {
        coproc(d, hw1, hw2);
        return;
    }
    if (two) {
        if ((op1 & 0x30) == 0x20 && !(hw2 & 0x10))
            fp_v8(d, hw1, hw2);
        else
            undefined(d, insn, 4);
        return;
    }
    if ((op1 & 0x20) == 0)
        fp_load_store(d, hw1, hw2);
    else if (hw2 & 0x10)
        fp_transfer(d, hw1, hw2);
    else
        fp_dp(d, hw1, hw2);
}

static void t32(dis_t *d, uint16_t hw1, uint16_t hw2)
{
    uint32_t insn = (uint32_t)hw1 << 16 | hw2;
    bool v6m = d->flags & DISASM_V6M;
    unsigned op1 = (hw1 >> 11) & 3, op2 = (hw1 >> 4) & 0x7f;
    if (op1 == 2 && (hw2 & 0x8000)) {
        t32_branch_misc(d, hw1, hw2);
        return;
    }
    if (v6m) {
        undefined(d, insn, 4);
        return;
    }
    if (op1 == 1) {
        if ((op2 & 0x64) == 0x00)
            t32_ldm_stm(d, hw1, hw2);
        else if ((op2 & 0x64) == 0x04)
            t32_dual_excl(d, hw1, hw2);
        else if ((op2 & 0x60) == 0x20)
            t32_dp_shifted(d, hw1, hw2);
        else
            t32_coproc_fp(d, hw1, hw2);
        return;
    }
    if (op1 == 2) {
        if (op2 & 0x20)
            t32_plain_imm(d, hw1, hw2);
        else
            t32_dp_modimm(d, hw1, hw2);
        return;
    }
    if ((op2 & 0x71) == 0x00) {
        t32_store(d, hw1, hw2);
        return;
    }
    if ((op2 & 0x67) == 0x01 || (op2 & 0x67) == 0x03 || (op2 & 0x67) == 0x05) {
        t32_load(d, hw1, hw2);
        return;
    }
    if ((op2 & 0x70) == 0x20) {
        t32_dp_reg(d, hw1, hw2);
        return;
    }
    if ((op2 & 0x78) == 0x30) {
        t32_mul(d, hw1, hw2);
        return;
    }
    if ((op2 & 0x78) == 0x38) {
        t32_long_mul(d, hw1, hw2);
        return;
    }
    if (op2 & 0x40) {
        t32_coproc_fp(d, hw1, hw2);
        return;
    }
    undefined(d, insn, 4);
}

bool disasm_is_32bit(uint16_t hw1)
{
    return (hw1 >> 11) >= 0x1d;
}

unsigned disasm_thumb(uint32_t addr, uint16_t hw1, uint16_t hw2, unsigned flags, uint8_t *itstate,
                      disasm_insn_t *out)
{
    memset(out, 0, sizeof *out);
    dis_t d = {.o = out, .addr = addr, .flags = flags, .cond = -1};
    uint8_t it = itstate ? *itstate : 0;
    bool in_it = (it & 15) != 0;
    if (in_it)
        d.cond = it >> 4;
    out->len = disasm_is_32bit(hw1) ? 4 : 2;
    if (out->len == 4)
        t32(&d, hw1, hw2);
    else
        t16(&d, hw1, in_it);
    if (itstate) {
        if (in_it)
            it = (it & 7) == 0 ? 0 : (uint8_t)((it & 0xe0) | ((it << 1) & 0x1f));
        // A new IT instruction starts its block after the old one's state has moved on.
        if (out->len == 2 && (hw1 & 0xff00) == 0xbf00 && (hw1 & 15) && !(flags & DISASM_V6M))
            it = (uint8_t)(hw1 & 0xff);
        *itstate = it;
    }
    return out->len;
}
