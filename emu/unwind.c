#include <stdio.h>
#include <string.h>

#include "elf.h"
#include "unwind.h"

// A frame's registers, with a bit in known for each whose value is known.
typedef struct {
    uint32_t r[16];
    uint32_t known;
} regs_t;

// How to find a register's value in the caller, as DWARF's call frame information gives it.
enum { R_SAME, R_UNDEF, R_OFFSET, R_VAL_OFFSET, R_REG };

typedef struct {
    uint8_t kind;
    int32_t val;
} rule_t;

// The caller's stack pointer, the CFA, is cfa_reg's value plus cfa_off.
typedef struct {
    uint8_t cfa_reg;
    int32_t cfa_off;
    rule_t rule[16];
} row_t;

typedef struct {
    uint32_t code_align;
    int32_t data_align;
    uint32_t ra;
    const uint8_t *insns, *end;
} cie_t;

enum { STEP_OK, STEP_END, STEP_FAIL };

static bool rd32(cpu_t *c, uint32_t a, uint32_t *v)
{
    bool ok = !(a & 3);
    if (ok)
        *v = peek_read(c, a, 4, &ok);
    return ok;
}

static bool rd16(cpu_t *c, uint32_t a, uint16_t *v)
{
    bool ok = !(a & 1);
    if (ok)
        *v = (uint16_t)peek_read(c, a, 2, &ok);
    return ok;
}

// Where code runs from: the boot ROM, flash through XIP, and SRAM.
static bool code_addr(uint32_t a)
{
    return (a && a < 0x8000) || (a >> 24) == 0x10 || (a >= 0x20000000 && a < 0x20082000);
}

static bool stack_addr(uint32_t a)
{
    return a >= 0x20000000 && a <= 0x20082000;
}

// The target of a 32-bit B or BL, whose offsets are encoded alike, at addr.
static uint32_t branch_target(uint32_t addr, uint16_t hw1, uint16_t hw2)
{
    uint32_t s = (hw1 >> 10) & 1, i1 = !(((hw2 >> 13) & 1) ^ s), i2 = !(((hw2 >> 11) & 1) ^ s);
    uint32_t imm = s << 24 | i1 << 23 | i2 << 22 | (hw1 & 0x3ffu) << 12 | (hw2 & 0x7ffu) << 1;
    return addr + 4 + (uint32_t)((int32_t)(imm << 7) >> 7);
}

// Whether the instruction before ra is a BL or a BLX through a register, as a return address has,
// with where a BL went.
static bool call_before(cpu_t *c, uint32_t ra, bool *bl, uint32_t *to)
{
    uint16_t hw1, hw2;
    *bl = rd16(c, ra - 4, &hw1) && rd16(c, ra - 2, &hw2) && (hw1 & 0xf800) == 0xf000 && (hw2 & 0xd000) == 0xd000;
    if (*bl) {
        *to = branch_target(ra - 4, hw1, hw2);
        return true;
    }
    return rd16(c, ra - 2, &hw2) && (hw2 & 0xff87) == 0x4780;
}

static bool after_call(cpu_t *c, uint32_t ra)
{
    bool bl;
    uint32_t to;
    return call_before(c, ra, &bl, &to);
}

static bool is_excret(uint32_t v)
{
    return (v & 0xffffff00u) == 0xffffff00u;
}

// Whether a value found for a frame's return address could be one: an EXC_RETURN, or a Thumb address
// in code just after a call.
static bool plausible(cpu_t *c, uint32_t ra)
{
    return is_excret(ra) || ((ra & 1) && code_addr(ra & ~1u) && after_call(c, ra & ~1u));
}

// ---------------------------------------------------------------------------------------------
// Call frame information

static bool uleb(const uint8_t **p, const uint8_t *end, uint32_t *v)
{
    uint32_t r = 0;
    for (unsigned shift = 0; *p < end; shift += 7) {
        uint8_t b = *(*p)++;
        if (shift < 32)
            r |= (uint32_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) {
            *v = r;
            return true;
        }
    }
    return false;
}

static bool sleb(const uint8_t **p, const uint8_t *end, int32_t *v)
{
    uint32_t r = 0;
    unsigned shift = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        if (shift < 32)
            r |= (uint32_t)(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80)) {
            if (shift < 32 && (b & 0x40))
                r |= ~0u << shift;
            *v = (int32_t)r;
            return true;
        }
    }
    return false;
}

static uint32_t le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool parse_cie(const elf_symbols_t *s, uint32_t at, cie_t *cie)
{
    if (s->frame_len < 9 || at > s->frame_len - 9 || le32(s->frame + at) > s->frame_len - at - 4)
        return false;
    const uint8_t *base = s->frame + at, *end = base + 4 + le32(base);
    if (end < base + 9 || le32(base + 4) != 0xffffffffu)
        return false;
    const uint8_t *p = base + 8;
    uint8_t version = *p++;
    // GCC's .debug_frame has no augmentation; anything else may change how the rest reads.
    if (p >= end || *p++ != 0)
        return false;
    if (version >= 4)
        p += 2;
    if (!uleb(&p, end, &cie->code_align) || !sleb(&p, end, &cie->data_align))
        return false;
    if (version == 1)
        cie->ra = p < end ? *p++ : 14;
    else if (!uleb(&p, end, &cie->ra))
        return false;
    cie->insns = p;
    cie->end = end;
    return cie->ra < 16;
}

static void set_rule(row_t *row, uint32_t reg, uint8_t kind, int32_t val)
{
    // Registers past r15, the floating-point ones, play no part in finding the caller.
    if (reg < 16)
        row->rule[reg] = (rule_t){kind, val};
}

// Runs the instructions until the location passes target, leaving the row in effect there.
static bool run_cfi(const uint8_t *p, const uint8_t *end, const cie_t *cie, row_t *row, const row_t *initial,
                    uint32_t *loc, uint32_t target)
{
    row_t saved[4];
    int depth = 0;
    while (p < end) {
        uint8_t op = *p++;
        uint32_t reg, off, delta = 0;
        int32_t soff;
        bool advance = false;
        switch (op >> 6) {
        case 1:
            delta = (op & 0x3f) * cie->code_align;
            advance = true;
            break;
        case 2:
            if (!uleb(&p, end, &off))
                return false;
            set_rule(row, op & 0x3f, R_OFFSET, (int32_t)off * cie->data_align);
            continue;
        case 3:
            if ((op & 0x3f) < 16)
                row->rule[op & 0x3f] = initial->rule[op & 0x3f];
            continue;
        }
        if (!advance) {
            switch (op) {
            case 0x00:
                break;
            case 0x01:
                if (end - p < 4)
                    return false;
                if (le32(p) > target)
                    return true;
                *loc = le32(p);
                p += 4;
                break;
            case 0x02:
                if (p >= end)
                    return false;
                delta = *p++ * cie->code_align;
                advance = true;
                break;
            case 0x03:
                if (end - p < 2)
                    return false;
                delta = (uint32_t)(p[0] | p[1] << 8) * cie->code_align;
                p += 2;
                advance = true;
                break;
            case 0x04:
                if (end - p < 4)
                    return false;
                delta = le32(p) * cie->code_align;
                p += 4;
                advance = true;
                break;
            case 0x05:
                if (!uleb(&p, end, &reg) || !uleb(&p, end, &off))
                    return false;
                set_rule(row, reg, R_OFFSET, (int32_t)off * cie->data_align);
                break;
            case 0x06:
                if (!uleb(&p, end, &reg))
                    return false;
                if (reg < 16)
                    row->rule[reg] = initial->rule[reg];
                break;
            case 0x07:
            case 0x08:
                if (!uleb(&p, end, &reg))
                    return false;
                set_rule(row, reg, op == 0x07 ? R_UNDEF : R_SAME, 0);
                break;
            case 0x09:
                if (!uleb(&p, end, &reg) || !uleb(&p, end, &off))
                    return false;
                set_rule(row, reg, R_REG, (int32_t)off);
                break;
            case 0x0a:
                if (depth == 4)
                    return false;
                saved[depth++] = *row;
                break;
            case 0x0b:
                if (!depth)
                    return false;
                *row = saved[--depth];
                break;
            case 0x0c:
                if (!uleb(&p, end, &reg) || !uleb(&p, end, &off))
                    return false;
                row->cfa_reg = (uint8_t)(reg < 16 ? reg : 16);
                row->cfa_off = (int32_t)off;
                break;
            case 0x0d:
                if (!uleb(&p, end, &reg))
                    return false;
                row->cfa_reg = (uint8_t)(reg < 16 ? reg : 16);
                break;
            case 0x0e:
                if (!uleb(&p, end, &off))
                    return false;
                row->cfa_off = (int32_t)off;
                break;
            case 0x11:
            case 0x15:
                if (!uleb(&p, end, &reg) || !sleb(&p, end, &soff))
                    return false;
                set_rule(row, reg, op == 0x11 ? R_OFFSET : R_VAL_OFFSET, soff * cie->data_align);
                break;
            case 0x12:
                if (!uleb(&p, end, &reg) || !sleb(&p, end, &soff))
                    return false;
                row->cfa_reg = (uint8_t)(reg < 16 ? reg : 16);
                row->cfa_off = soff * cie->data_align;
                break;
            case 0x13:
                if (!sleb(&p, end, &soff))
                    return false;
                row->cfa_off = soff * cie->data_align;
                break;
            case 0x14:
                if (!uleb(&p, end, &reg) || !uleb(&p, end, &off))
                    return false;
                set_rule(row, reg, R_VAL_OFFSET, (int32_t)off * cie->data_align);
                break;
            case 0x2e:
                if (!uleb(&p, end, &off))
                    return false;
                break;
            case 0x2f:
                if (!uleb(&p, end, &reg) || !uleb(&p, end, &off))
                    return false;
                set_rule(row, reg, R_OFFSET, -(int32_t)off * cie->data_align);
                break;
            default:
                // DWARF expressions and the like, which GCC does not use for these chips.
                return false;
            }
        }
        if (advance) {
            if (*loc + delta > target)
                return true;
            *loc += delta;
        }
    }
    return true;
}

static bool cfi_row(const elf_symbols_t *s, uint32_t addr, row_t *row)
{
    uint32_t cie_at, fde_at;
    cie_t cie;
    if (!elf_frame_entry(s, addr, &cie_at, &fde_at) || !parse_cie(s, cie_at, &cie))
        return false;
    const uint8_t *fde = s->frame + fde_at, *end = fde + 4 + le32(fde);
    if (end > s->frame + s->frame_len || end < fde + 16)
        return false;
    // Hand-written code is often marked only with where it starts and ends, which says nothing of
    // what it pushes, so its instructions are gone by instead.
    bool rules = false;
    for (const uint8_t *p = fde + 16; p < end; p++)
        rules |= *p != 0;
    if (!rules)
        return false;
    memset(row, 0, sizeof(*row));
    row->cfa_reg = 13;
    uint32_t loc = le32(fde + 8) & ~1u;
    if (!run_cfi(cie.insns, cie.end, &cie, row, row, &loc, 0xffffffffu))
        return false;
    row_t initial = *row;
    return run_cfi(fde + 16, end, &cie, row, &initial, &loc, addr) && row->rule[13].kind == R_SAME;
}

// ---------------------------------------------------------------------------------------------
// Prologues

static uint32_t expand_imm(uint32_t imm12)
{
    uint32_t b = imm12 & 0xff;
    if (!(imm12 >> 10)) {
        switch ((imm12 >> 8) & 3) {
        case 0: return b;
        case 1: return b << 16 | b;
        case 2: return b << 24 | b << 8;
        default: return b * 0x01010101u;
        }
    }
    uint32_t v = 0x80 | (imm12 & 0x7f), rot = imm12 >> 7;
    return v >> rot | v << (32 - rot);
}

// The stack that the function's instructions before end have pushed and taken: GCC's prologues push
// registers, with PUSH, STMDB or STR, then take room for locals with SUB or VPUSH, before anything
// else moves the stack pointer.
static bool prologue_row(cpu_t *c, const elf_symbols_t *s, uint32_t addr, uint32_t end, row_t *row)
{
    uint32_t start, size;
    if (!elf_function_at(s, addr, &start, &size))
        return false;
    if (end - start > 4096)
        end = start + 4096;
    memset(row, 0, sizeof(*row));
    row->cfa_reg = 13;
    int32_t off = 0;
    for (uint32_t a = start; a < end;) {
        uint16_t hw1 = 0, hw2 = 0;
        if (!rd16(c, a, &hw1))
            return false;
        bool wide = (hw1 >> 11) >= 0x1d;
        if (wide && !rd16(c, a + 2, &hw2))
            return false;
        a += wide ? 4 : 2;
        uint32_t list = 0, take = 0;
        if (!wide && (hw1 & 0xfe00) == 0xb400)
            list = (hw1 & 0xff) | (hw1 & 0x100 ? 1u << 14 : 0);
        else if (wide && hw1 == 0xe92d)
            list = hw2 & 0x5fff;
        else if (wide && hw1 == 0xf84d && (hw2 & 0x0fff) == 0x0d04)
            list = 1u << (hw2 >> 12);
        else if (!wide && (hw1 & 0xff80) == 0xb080)
            take = (hw1 & 0x7f) << 2;
        else if (wide && (hw1 & 0xfbef) == 0xf1ad && (hw2 & 0x8f00) == 0x0d00)
            take = expand_imm(((hw1 >> 10) & 1u) << 11 | ((hw2 >> 12) & 7u) << 8 | (hw2 & 0xffu));
        else if (wide && (hw1 & 0xfbff) == 0xf2ad && (hw2 & 0x8f00) == 0x0d00)
            take = ((hw1 >> 10) & 1u) << 11 | ((hw2 >> 12) & 7u) << 8 | (hw2 & 0xffu);
        else if (wide && (hw1 & 0xffbf) == 0xed2d && (hw2 & 0x0e00) == 0x0a00)
            take = (hw2 & 0xffu) << 2;
        // Hand-written code may keep its return address in another register instead of pushing it.
        if (!wide && (hw1 & 0xff78) == 0x4670 && row->rule[14].kind == R_SAME) {
            unsigned rd = (hw1 & 7) | (hw1 >> 4 & 8);
            if (rd != 13 && rd != 15)
                row->rule[14] = (rule_t){R_REG, (int32_t)rd};
        }
        if (list) {
            off += 4 * __builtin_popcount(list);
            int slot = 0;
            // A register's first save holds the caller's value: Thumb-1 code pushes r8-r11 a second
            // time through registers it has already saved.
            for (int r = 0; r < 16; r++)
                if (list >> r & 1) {
                    if (row->rule[r].kind == R_SAME)
                        row->rule[r] = (rule_t){R_OFFSET, -off + 4 * slot};
                    slot++;
                }
        }
        off += (int32_t)take;
    }
    row->cfa_off = off;
    return true;
}

// Whether a 16-bit instruction changes only r0-r7, the flags or memory, or is a conditional branch,
// which is followed as if not taken, or an IT, whose instructions are followed as if they all ran:
// either way leads to a return of the same function with the same stack given back.
static bool low_only(uint16_t hw)
{
    unsigned top = hw >> 8;
    if (top < 0x44 || top == 0x45 || (top >= 0x48 && top < 0xb0) || (top >= 0xc0 && top < 0xde))
        return true;
    if (top == 0x44)
        return !(hw & 0x80);
    return top == 0xb1 || top == 0xb2 || top == 0xb3 || top == 0xb6 || top == 0xb9 || top == 0xba || top == 0xbb ||
           top == 0xbf;
}

// The caller's registers by following the instructions from pc to the function's return, when they
// only restore registers and give back stack on the way: GCC's call frame information leaves out
// Thumb-1 epilogues and the last one of a Thumb-2 function.
static int epilogue(cpu_t *c, const elf_symbols_t *s, uint32_t pc, const regs_t *rs, regs_t *out, uint32_t *ra,
                    bool lax)
{
    if (!(rs->known >> 13 & 1))
        return STEP_FAIL;
    uint32_t start = 0, size = 0;
    bool named = elf_function_at(s, pc, &start, &size);
    // With lax, for a named function with no frame information of its own, instructions that leave
    // the stack pointer alone are passed over as well and calls are taken to have returned.
    if (lax && !named)
        return STEP_FAIL;
    regs_t r = *rs;
    // Low registers that instructions passed over may have changed, which cannot be used on the
    // way, though those of r4-r7 that the function does not restore still hold the caller's values.
    uint32_t dirty = 0;
    for (int steps = 0; steps < (lax ? 256 : 16); steps++) {
        uint16_t hw1 = 0, hw2 = 0;
        if (lax && pc - start >= size)
            return STEP_FAIL;
        if (!rd16(c, pc, &hw1))
            return STEP_FAIL;
        bool wide = (hw1 >> 11) >= 0x1d;
        if (wide && !rd16(c, pc + 2, &hw2))
            return STEP_FAIL;
        uint32_t list = 0, give = 0;
        bool ret = false;
        if (!wide && (hw1 & 0xff80) == 0xb000)
            give = (hw1 & 0x7f) << 2;
        else if (wide && (hw1 & 0xfbef) == 0xf10d && (hw2 & 0x8f00) == 0x0d00)
            give = expand_imm(((hw1 >> 10) & 1u) << 11 | ((hw2 >> 12) & 7u) << 8 | (hw2 & 0xffu));
        else if (wide && (hw1 & 0xfbff) == 0xf20d && (hw2 & 0x8f00) == 0x0d00)
            give = ((hw1 >> 10) & 1u) << 11 | ((hw2 >> 12) & 7u) << 8 | (hw2 & 0xffu);
        else if (wide && (hw1 & 0xffbf) == 0xecbd && (hw2 & 0x0e00) == 0x0a00)
            give = (hw2 & 0xffu) << 2;
        else if (!wide && (hw1 & 0xfe00) == 0xbc00)
            list = (hw1 & 0xff) | (hw1 & 0x100 ? 1u << 15 : 0);
        else if (wide && hw1 == 0xe8bd && !(hw2 & 0x2000))
            list = hw2;
        else if (wide && hw1 == 0xf85d && (hw2 & 0x0fff) == 0x0b04 && (hw2 >> 12) != 13)
            list = 1u << (hw2 >> 12);
        else if (!wide && (hw1 & 0xff00) == 0x4600) {
            // MOV: a function with a frame pointer gives back what it took at run time with MOV sp,
            // and a Thumb-1 function restores r8-r11 through the low registers it pops them into.
            unsigned rd = (hw1 & 7) | (hw1 >> 4 & 8), rm = (hw1 >> 3) & 0xf;
            bool known = (r.known & ~dirty) >> rm & 1;
            if (rd == 15 || rm == 15 || (rd == 13 && !known))
                return STEP_FAIL;
            r.r[rd] = r.r[rm];
            r.known = known ? r.known | 1u << rd : r.known & ~(1u << rd);
            dirty &= ~(1u << rd);
            pc += 2;
            continue;
        } else if (!wide && hw1 == 0x4770)
            ret = true;
        else if (!wide && (hw1 & 0xff87) == 0x4700) {
            unsigned rm = (hw1 >> 3) & 0xf;
            uint32_t fstart, fsize;
            if (rm == 13 || rm == 15 || !((r.known & ~dirty) >> rm & 1))
                return STEP_FAIL;
            r.known &= ~(dirty & 0xfu);
            // BX through another register returns to the address hand-written code moved from LR or
            // popped into it, unless it goes to a function's start, as a veneer's tail call does.
            bool entry = elf_function_at(s, r.r[rm], &fstart, &fsize) && fstart == (r.r[rm] & ~1u);
            if (!entry && plausible(c, r.r[rm])) {
                *ra = r.r[rm];
                *out = r;
                return STEP_OK;
            }
            ret = true;
        } else if ((!wide && (hw1 & 0xf800) == 0xe000) || (wide && (hw1 & 0xf800) == 0xf000 && (hw2 & 0xd000) == 0x9000)) {
            uint32_t to = wide ? branch_target(pc, hw1, hw2) : pc + 4 + (uint32_t)((int32_t)((uint32_t)hw1 << 21) >> 20);
            uint32_t fstart, fsize;
            // A branch to the start of another function is a tail call, which returns where LR says.
            if (named && to - start >= size && elf_function_at(s, to, &fstart, &fsize) && fstart == to) {
                ret = true;
            } else {
                pc = to;
                continue;
            }
        } else if (lax && !wide && (hw1 & 0xff80) == 0xb080) {
            r.r[13] -= (hw1 & 0x7fu) << 2;
            pc += 2;
            continue;
        } else if (lax && (wide ? (hw1 & 0xf800) == 0xf000 && (hw2 & 0xd000) == 0xd000 : (hw1 & 0xff87) == 0x4780)) {
            uint32_t offset;
            const char *callee = wide ? elf_symbol_at(s, branch_target(pc, hw1, hw2), &offset) : NULL;
            // A Thumb-1 switch calls a helper that takes the table of offsets after the call.
            if (callee && !strncmp(callee, "__gnu_thumb1_case", 17))
                return STEP_FAIL;
            r.known &= ~0x500fu;
            pc += wide ? 4 : 2;
            continue;
        } else if (lax && !wide && low_only(hw1)) {
            dirty |= 0xff;
            pc += 2;
            continue;
        } else {
            return STEP_FAIL;
        }
        if (ret) {
            if (!(r.known >> 14 & 1))
                return STEP_FAIL;
            r.known &= ~(dirty & 0xfu);
            *ra = r.r[14];
            *out = r;
            return STEP_OK;
        }
        for (int i = 0; i < 16; i++)
            if (list >> i & 1) {
                if (!rd32(c, r.r[13], &r.r[i]))
                    return STEP_FAIL;
                r.known |= 1u << i;
                dirty &= ~(1u << i);
                r.r[13] += 4;
            }
        r.r[13] += give;
        if (list >> 15 & 1) {
            r.known &= ~(dirty & 0xfu);
            *ra = r.r[15];
            *out = r;
            return STEP_OK;
        }
        pc += wide ? 4 : 2;
    }
    return STEP_FAIL;
}

// ---------------------------------------------------------------------------------------------
// Frames

// The caller's registers by the row, and the address it returns to.
static int apply(cpu_t *c, const row_t *row, const regs_t *rs, regs_t *out, uint32_t *ra)
{
    if (row->cfa_reg > 15 || !(rs->known >> row->cfa_reg & 1))
        return STEP_FAIL;
    uint32_t cfa = rs->r[row->cfa_reg] + (uint32_t)row->cfa_off;
    *out = *rs;
    for (int i = 0; i < 16; i++) {
        const rule_t *u = &row->rule[i];
        uint32_t v;
        if (i == 13 || u->kind == R_SAME)
            continue;
        if (u->kind == R_OFFSET && rd32(c, cfa + (uint32_t)u->val, &v)) {
            out->r[i] = v;
            out->known |= 1u << i;
        } else if (u->kind == R_VAL_OFFSET) {
            out->r[i] = cfa + (uint32_t)u->val;
            out->known |= 1u << i;
        } else if (u->kind == R_REG && u->val < 16 && (rs->known >> u->val & 1)) {
            out->r[i] = rs->r[u->val];
            out->known |= 1u << i;
        } else {
            out->known &= ~(1u << i);
        }
    }
    out->r[13] = cfa;
    out->known |= 1u << 13;
    // The outermost frame marks its return address as undefined.
    if (row->rule[14].kind == R_UNDEF)
        return STEP_END;
    if (!(out->known >> 14 & 1))
        return STEP_FAIL;
    *ra = out->r[14];
    return STEP_OK;
}

// The registers an exception stacked when it interrupted the caller, found by its EXC_RETURN value.
static bool unstack(cpu_t *c, uint32_t excret, uint32_t psp, regs_t *rs, unsigned *exception)
{
    uint32_t frame = excret & 4 ? psp : rs->r[13];
    // Taken from Secure code into Non-secure state, the exception stacked r4-r11 and a signature first.
    if (c->v8 && !(excret & 0x20))
        frame += 40;
    uint32_t w[8];
    for (int i = 0; i < 8; i++)
        if (!rd32(c, frame + 4 * i, &w[i]))
            return false;
    // The Thumb bit in the stacked xPSR, which every M-profile core has set.
    if (!(w[7] & 1u << 24) || !code_addr(w[6] & ~1u))
        return false;
    for (int i = 0; i < 4; i++)
        rs->r[i] = w[i];
    rs->r[12] = w[4];
    rs->r[14] = w[5];
    rs->r[15] = w[6] & ~1u;
    rs->known |= 0x500f | 1u << 15;
    uint32_t size = 32;
    if (!(excret & 0x10))
        size += 72;
    if (w[7] & 1u << 9)
        size += 4;
    rs->r[13] = frame + size;
    *exception = w[7] & 0x1ff;
    return true;
}

// Without names, whether lr still holds the return address of the call that led to pc, rather than
// that of a call pc's function made since and returned from: that call returns to before pc, and
// went to a function that is not pc's. pushed says whether the call went straight to pc's function,
// which will then likely have saved the same LR on the stack.
static bool lr_returns_from(cpu_t *c, uint32_t pc, uint32_t lr, bool *pushed)
{
    bool bl;
    uint32_t to = 0;
    if (!(lr & 1) || !code_addr(lr & ~1u) || !call_before(c, lr & ~1u, &bl, &to))
        return false;
    lr &= ~1u;
    *pushed = !bl || (to <= pc && pc - to < 4096);
    return lr > pc || (bl && lr <= to && to <= pc);
}

void unwind_start(chip_t *m, int core, unwind_start_t *from)
{
    const cpu_t *c = &m->core[core];
    memcpy(from->r, c->r, sizeof(from->r));
    from->ipsr = c->ipsr;
    from->control = c->ns ? c->control_ns : c->control;
    from->psp = c->ns ? c->psp_ns : c->psp;
}

int unwind_calls(chip_t *m, int core, unwind_frame_t *out, int max)
{
    if (!m || core < 0 || core > 1 || max <= 0)
        return 0;
    unwind_start_t from;
    unwind_start(m, core, &from);
    return unwind_calls_from(m, core, &from, out, max);
}

int unwind_calls_from(chip_t *m, int core, const unwind_start_t *from, unwind_frame_t *out, int max)
{
    if (!m || core < 0 || core > 1 || max <= 0)
        return 0;
    cpu_t *c = &m->core[core];
    const elf_symbols_t *s = m->symbols;
    uint32_t main_at = s ? s->main_at : 0, main_size = s ? s->main_size : 0;
    regs_t rs = {.known = 0xffff};
    memcpy(rs.r, from->r, sizeof(rs.r));
    unsigned exception = from->ipsr & 0x1ff;
    uint32_t psp = exception == 0 && (from->control & 2) ? from->r[13] : from->psp;
    bool exact = true;
    uint8_t how = UNWIND_REGS;
    int n = 0;
    while (n < max) {
        uint32_t pc = rs.r[15] & ~1u;
        out[n++] = (unwind_frame_t){pc, rs.r[13], (uint16_t)exception, how};
        if (pc - main_at < main_size)
            return n;
        // A return address follows the call, which may have been the function's last instruction.
        uint32_t addr = exact ? pc : pc - 2;
        row_t row;
        uint8_t next = UNWIND_CODE;
        regs_t caller;
        uint32_t ra = 0;
        int step = epilogue(c, s, pc, &rs, &caller, &ra, false);
        if (step == STEP_OK && !plausible(c, ra))
            step = STEP_FAIL;
        if (step == STEP_FAIL && cfi_row(s, addr, &row)) {
            next = UNWIND_CFI;
            step = apply(c, &row, &rs, &caller, &ra);
            if (step == STEP_OK && !plausible(c, ra))
                step = STEP_FAIL;
        }
        if (step == STEP_FAIL) {
            next = UNWIND_CODE;
            step = epilogue(c, s, pc, &rs, &caller, &ra, true);
            if (step == STEP_OK && !plausible(c, ra))
                step = STEP_FAIL;
        }
        if (step == STEP_FAIL && prologue_row(c, s, addr, pc, &row)) {
            next = UNWIND_CODE;
            step = apply(c, &row, &rs, &caller, &ra);
            if (step == STEP_OK && !plausible(c, ra))
                step = STEP_FAIL;
            // LR that returns into this function before pc is left from a call the function made,
            // by hand-written code that keeps its own return address somewhere the prologue does
            // not show.
            uint32_t start, size;
            if (step == STEP_OK && row.rule[14].kind == R_SAME && elf_function_at(s, pc, &start, &size) &&
                (ra & ~1u) - start < size && (ra & ~1u) <= pc)
                step = STEP_FAIL;
        }
        // An exception handler with no names to go by that has not yet pushed anything.
        if (step == STEP_FAIL && exact && (rs.known >> 14 & 1) && is_excret(rs.r[14])) {
            caller = rs;
            ra = rs.r[14];
            step = STEP_OK;
        }
        if (step == STEP_END)
            return n;
        if (step == STEP_FAIL)
            break;
        if (is_excret(ra)) {
            if (!unstack(c, ra, psp, &caller, &exception))
                break;
            how = UNWIND_EXCEPTION;
            exact = true;
        } else {
            if (!code_addr(ra & ~1u) || caller.r[13] < rs.r[13] || (caller.r[13] == rs.r[13] && (ra & ~1u) == pc))
                break;
            caller.r[15] = ra & ~1u;
            // The call itself overwrote the caller's own LR, and what it called may have changed
            // r0-r3; r12 is kept, as hand-written code that returns through it counts on.
            caller.known &= ~0x400fu;
            how = next;
            exact = false;
        }
        rs = caller;
    }
    // Without frame information or names the rest is guessed at from what looks like a return
    // address, in LR and then in words above the stack pointer, unless callers already found from
    // the code led into code with no names, which is most likely the bottom of the stack, as the
    // boot ROM code that calls a core's first function is.
    for (int i = 1; i < n; i++)
        if (out[i].how != UNWIND_EXCEPTION)
            return n;
    uint32_t sp = out[n - 1].sp, lr = 0;
    // The SDK gives each core a stack of its own in one of the two 4 KB scratch banks.
    uint32_t scratch = m->rp2040 ? 0x20040000 : 0x20080000, top = sp + 4096;
    if (sp - scratch < 0x2000)
        top = (sp & ~0xfffu) + 0x1000;
    bool pushed = false;
    if ((rs.known >> 14 & 1) && lr_returns_from(c, out[n - 1].pc, rs.r[14], &pushed)) {
        lr = rs.r[14] & ~1u;
        if (n < max)
            out[n++] = (unwind_frame_t){lr, sp, (uint16_t)exception, UNWIND_SCAN};
        if (lr - main_at < main_size)
            return n;
    }
    // A handler pushes its EXC_RETURN last, just below the registers the exception stacked.
    bool first = true;
    for (uint32_t a = sp; n < max && a + 4 <= top && stack_addr(a + 4); a += 4) {
        uint32_t w;
        if (!rd32(c, a, &w))
            break;
        regs_t ex = {.r[13] = a + 4, .known = 1u << 13};
        // In Thread mode an EXC_RETURN on the stack is left from an exception that has ended.
        if (exception && is_excret(w) && unstack(c, w, psp, &ex, &exception)) {
            out[n++] = (unwind_frame_t){ex.r[15], ex.r[13], (uint16_t)exception, UNWIND_EXCEPTION};
            if (ex.r[15] - main_at < main_size)
                break;
            lr = 0;
            pushed = false;
            first = true;
            if (n < max && lr_returns_from(c, ex.r[15], ex.r[14], &pushed)) {
                lr = ex.r[14] & ~1u;
                out[n++] = (unwind_frame_t){lr, ex.r[13], (uint16_t)exception, UNWIND_SCAN};
                if (lr - main_at < main_size)
                    break;
            }
            a = ex.r[13] - 4;
            continue;
        }
        uint32_t ra = w & ~1u;
        if (!(w & 1) || !code_addr(ra) || !after_call(c, ra))
            continue;
        // A function that LR's call went straight to and that calls others saved that LR first.
        bool repeat = first && pushed && ra == lr;
        first = false;
        if (repeat)
            continue;
        out[n++] = (unwind_frame_t){ra, a + 4, (uint16_t)exception, UNWIND_SCAN};
        if (ra - main_at < main_size)
            break;
    }
    return n;
}

const char *unwind_exception_name(unsigned exception, char *buf, size_t len)
{
    static const char *const names[16] = {NULL,      "Reset", "NMI", "HardFault",    "MemManage", "BusFault",
                                          "UsageFault", "SecureFault", NULL, NULL, NULL, "SVCall",
                                          "DebugMonitor", NULL, "PendSV", "SysTick"};
    if (exception < 16 && names[exception])
        snprintf(buf, len, "%s", names[exception]);
    else if (exception >= 16)
        snprintf(buf, len, "IRQ %u", exception - 16);
    else
        snprintf(buf, len, "exception %u", exception);
    return buf;
}
