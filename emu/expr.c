#include "expr.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chip.h"
#include "debug.h"
#include "elf.h"

enum {
    OP_NUM,
    OP_REG,
    OP_CORE,
    OP_LOAD,
    OP_NEG,
    OP_NOT,
    OP_INV,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_MOD,
    OP_AND,
    OP_OR,
    OP_XOR,
    OP_SHL,
    OP_SHR,
    OP_EQ,
    OP_NE,
    OP_LT,
    OP_LE,
    OP_GT,
    OP_GE,
    // && and || leave the left side's answer and skip the right side when it settles the result.
    OP_ANDTHEN,
    OP_ORELSE,
    OP_BOOL,
};

typedef struct {
    const char *p;
    expr_t *e;
    char *err;
    size_t errlen;
    bool hex, failed;
} parser_t;

static void fail(parser_t *ps, const char *fmt, const char *arg)
{
    if (!ps->failed)
        snprintf(ps->err, ps->errlen, fmt, arg);
    ps->failed = true;
}

static int emit(parser_t *ps, int op, int size, uint32_t v)
{
    if (ps->e->n == EXPR_MAX_OPS) {
        fail(ps, "%s", "The expression is too long.");
        return 0;
    }
    expr_op_t *o = &ps->e->ops[ps->e->n];
    o->op = (uint8_t)op;
    o->size = (uint8_t)size;
    o->v = v;
    return ps->e->n++;
}

static void skip(parser_t *ps)
{
    while (isspace((unsigned char)*ps->p))
        ps->p++;
}

static bool take(parser_t *ps, const char *tok)
{
    skip(ps);
    size_t n = strlen(tok);
    if (strncmp(ps->p, tok, n))
        return false;
    // A one-character operator must not be the start of a two-character one.
    char next = n == 1 ? ps->p[1] : 0;
    if ((tok[0] == '<' || tok[0] == '>') && (next == tok[0] || next == '='))
        return false;
    if ((tok[0] == '&' || tok[0] == '|') && next == tok[0])
        return false;
    if (tok[0] == '!' && next == '=')
        return false;
    ps->p += n;
    return true;
}

static void parse_expr(parser_t *ps);

static bool name_char(char c, bool first)
{
    return isalpha((unsigned char)c) || c == '_' || (!first && (isdigit((unsigned char)c) || c == '.' || c == '$'));
}

static void parse_primary(parser_t *ps)
{
    skip(ps);
    if (take(ps, "(")) {
        parse_expr(ps);
        if (!take(ps, ")"))
            fail(ps, "%s", "A ( has no ) to close it.");
        return;
    }
    if (isdigit((unsigned char)*ps->p)) {
        const char *start = ps->p;
        bool prefix = ps->p[0] == '0' && (ps->p[1] == 'x' || ps->p[1] == 'X');
        bool hex = prefix || ps->hex;
        if (prefix)
            ps->p += 2;
        uint64_t v = 0;
        for (;; ps->p++) {
            char c = *ps->p;
            int d = isdigit((unsigned char)c) ? c - '0' : hex && isxdigit((unsigned char)c) ? tolower(c) - 'a' + 10 : -1;
            if (d < 0)
                break;
            v = v * (hex ? 16 : 10) + (unsigned)d;
            if (v > UINT32_MAX) {
                fail(ps, "%s", "A number is larger than 32 bits.");
                return;
            }
        }
        if (name_char(*ps->p, false)) {
            char word[40];
            size_t n = 0;
            while (name_char(start[n], false) && n + 1 < sizeof(word)) {
                word[n] = start[n];
                n++;
            }
            word[n] = 0;
            fail(ps, "\"%s\" is not a number: hex numbers start with 0x.", word);
            return;
        }
        emit(ps, OP_NUM, 0, (uint32_t)v);
        return;
    }
    if (!name_char(*ps->p, true)) {
        if (*ps->p)
            fail(ps, "\"%.20s\" is not a value.", ps->p);
        else
            fail(ps, "%s", "The expression ends where a value should be.");
        return;
    }
    char name[96];
    size_t n = 0;
    while (name_char(*ps->p, n == 0)) {
        if (n + 1 < sizeof(name))
            name[n++] = *ps->p;
        ps->p++;
    }
    name[n] = 0;
    static const struct {
        const char *name;
        int size;
    } loads[] = {{"byte", 1}, {"half", 2}, {"word", 4}};
    for (size_t i = 0; i < sizeof(loads) / sizeof(loads[0]); i++)
        if (!strcmp(name, loads[i].name) && take(ps, "(")) {
            parse_expr(ps);
            if (!take(ps, ")"))
                fail(ps, "%s", "A ( has no ) to close it.");
            emit(ps, OP_LOAD, loads[i].size, 0);
            return;
        }
    if (!strcmp(name, "core")) {
        emit(ps, OP_CORE, 0, 0);
        return;
    }
    int id;
    if (debug_register_id(name, &id)) {
        emit(ps, OP_REG, 0, (uint32_t)id);
        return;
    }
    uint32_t addr, size;
    bool func;
    if (!elf_symbol_find(debug_symbols(), name, &addr, &size, &func)) {
        // An address such as abcd1234 may start with a letter.
        char *end;
        unsigned long long v = strtoull(name, &end, 16);
        if (ps->hex && !*end && v <= UINT32_MAX)
            emit(ps, OP_NUM, 0, (uint32_t)v);
        else
            fail(ps, "There is no register or symbol \"%s\".", name);
        return;
    }
    emit(ps, OP_NUM, 0, addr);
    if (!func && (size == 1 || size == 2 || size == 4))
        emit(ps, OP_LOAD, (int)size, 0);
}

static void parse_unary(parser_t *ps)
{
    skip(ps);
    if (take(ps, "-")) {
        parse_unary(ps);
        emit(ps, OP_NEG, 0, 0);
    } else if (take(ps, "+")) {
        parse_unary(ps);
    } else if (take(ps, "!")) {
        parse_unary(ps);
        emit(ps, OP_NOT, 0, 0);
    } else if (take(ps, "~")) {
        parse_unary(ps);
        emit(ps, OP_INV, 0, 0);
    } else if (take(ps, "*")) {
        parse_unary(ps);
        emit(ps, OP_LOAD, 4, 0);
    } else if (take(ps, "&")) {
        // The address of a variable is the value its name pushes before the load that reads it.
        int at = ps->e->n;
        parse_primary(ps);
        if (ps->failed)
            return;
        if (ps->e->n == at + 2 && ps->e->ops[at].op == OP_NUM && ps->e->ops[at + 1].op == OP_LOAD)
            ps->e->n--;
        else if (!(ps->e->n == at + 1 && ps->e->ops[at].op == OP_NUM))
            fail(ps, "%s", "& takes the name of a variable or function.");
    } else {
        parse_primary(ps);
    }
}

static const struct {
    const char *tok;
    int level, op;
} binops[] = {
    {"||", 1, OP_ORELSE}, {"&&", 2, OP_ANDTHEN}, {"|", 3, OP_OR},   {"^", 4, OP_XOR},   {"&", 5, OP_AND},
    {"==", 6, OP_EQ},     {"!=", 6, OP_NE},      {"<=", 7, OP_LE},  {">=", 7, OP_GE},   {"<<", 8, OP_SHL},
    {">>", 8, OP_SHR},    {"<", 7, OP_LT},       {">", 7, OP_GT},   {"+", 9, OP_ADD},   {"-", 9, OP_SUB},
    {"*", 10, OP_MUL},    {"/", 10, OP_DIV},     {"%", 10, OP_MOD},
};

static void parse_level(parser_t *ps, int level)
{
    if (level > 10) {
        parse_unary(ps);
        return;
    }
    parse_level(ps, level + 1);
    for (;;) {
        int op = -1;
        for (size_t i = 0; i < sizeof(binops) / sizeof(binops[0]) && op < 0; i++)
            if (binops[i].level == level && take(ps, binops[i].tok))
                op = binops[i].op;
        if (op < 0 || ps->failed)
            return;
        if (op == OP_ANDTHEN || op == OP_ORELSE) {
            int jump = emit(ps, op, 0, 0);
            parse_level(ps, level + 1);
            emit(ps, OP_BOOL, 0, 0);
            ps->e->ops[jump].v = (uint32_t)ps->e->n;
        } else {
            parse_level(ps, level + 1);
            emit(ps, op, 0, 0);
        }
    }
}

static void parse_expr(parser_t *ps)
{
    parse_level(ps, 1);
}

bool expr_parse(const char *text, bool hex, expr_t *e, char *err, size_t errlen)
{
    parser_t ps = {.p = text, .e = e, .err = err, .errlen = errlen, .hex = hex};
    e->n = 0;
    parse_expr(&ps);
    skip(&ps);
    if (!ps.failed && *ps.p == '=')
        fail(&ps, "%s", "Compare with ==, not =.");
    else if (!ps.failed && *ps.p)
        fail(&ps, "\"%.20s\" does not belong there.", ps.p);
    return !ps.failed;
}

uint32_t expr_peek(cpu_t *c, uint32_t addr, int size, bool *ok)
{
    chip_t *m = c->m;
    cpu_t *core = m->access_core;
    uint32_t seccfg = m->access_seccfg;
    uint32_t v = 0;
    *ok = true;
    if (addr % (uint32_t)size == 0) {
        v = peek_read(c, addr, size, ok);
    } else {
        for (int i = 0; i < size && *ok; i++)
            v |= (peek_read(c, addr + (uint32_t)i, 1, ok) & 0xff) << (8 * i);
    }
    // A watch may be reading in the middle of the access it is checking.
    m->access_core = core;
    m->access_seccfg = seccfg;
    return v;
}

static void string_at(cpu_t *c, uint32_t addr, char *out, size_t len)
{
    size_t at = 0;
    for (uint32_t i = 0; c && i < 64 && at + 5 < len; i++) {
        bool ok;
        uint32_t ch = expr_peek(c, addr + i, 1, &ok);
        if (!ok || !ch)
            break;
        if (ch == '\n')
            at += (size_t)snprintf(out + at, len - at, "\\n");
        else if (ch >= 0x20 && ch < 0x7f)
            out[at++] = (char)ch;
        else
            at += (size_t)snprintf(out + at, len - at, "\\x%02x", (unsigned)ch);
    }
    out[at] = 0;
}

void expr_format(cpu_t *c, uint32_t v, char fmt, char *out, size_t len)
{
    if (fmt == 'd') {
        snprintf(out, len, "%d", (int)(int32_t)v);
    } else if (fmt == 'x') {
        snprintf(out, len, "0x%x", (unsigned)v);
    } else if (fmt == 'c' && v >= 0x20 && v < 0x7f) {
        snprintf(out, len, "%c", (char)v);
    } else if (fmt == 'c') {
        snprintf(out, len, "\\x%02x", (unsigned)(v & 0xff));
    } else if (fmt == 's') {
        string_at(c, v, out, len);
    } else if (fmt == 'f') {
        float f;
        memcpy(&f, &v, sizeof(f));
        snprintf(out, len, "%g", (double)f);
    } else {
        snprintf(out, len, "%u", (unsigned)v);
    }
}

static bool run(const expr_t *e, int n, cpu_t *c, uint32_t *out)
{
    uint32_t st[EXPR_MAX_OPS];
    int sp = 0;
    for (int i = 0; i < n; i++) {
        const expr_op_t *o = &e->ops[i];
        uint32_t b = sp ? st[sp - 1] : 0;
        uint32_t a = sp > 1 ? st[sp - 2] : 0;
        bool ok = true;
        if (!c && (o->op == OP_REG || o->op == OP_CORE || o->op == OP_LOAD))
            return false;
        switch (o->op) {
        case OP_NUM: st[sp++] = o->v; continue;
        case OP_REG: st[sp++] = cpu_debug_read(c, (int)o->v); continue;
        case OP_CORE: st[sp++] = (uint32_t)c->id; continue;
        case OP_LOAD:
            st[sp - 1] = expr_peek(c, b, o->size, &ok);
            if (!ok)
                return false;
            continue;
        case OP_NEG: st[sp - 1] = 0u - b; continue;
        case OP_NOT: st[sp - 1] = !b; continue;
        case OP_INV: st[sp - 1] = ~b; continue;
        case OP_ANDTHEN:
        case OP_ORELSE:
            if ((o->op == OP_ANDTHEN) == !b) {
                st[sp - 1] = b != 0;
                i = (int)o->v - 1;
            } else {
                sp--;
            }
            continue;
        case OP_BOOL: st[sp - 1] = b != 0; continue;
        default: break;
        }
        uint32_t r;
        switch (o->op) {
        case OP_ADD: r = a + b; break;
        case OP_SUB: r = a - b; break;
        case OP_MUL: r = a * b; break;
        case OP_DIV:
        case OP_MOD:
            if (!b)
                return false;
            r = o->op == OP_DIV ? a / b : a % b;
            break;
        case OP_AND: r = a & b; break;
        case OP_OR: r = a | b; break;
        case OP_XOR: r = a ^ b; break;
        case OP_SHL: r = b > 31 ? 0 : a << b; break;
        case OP_SHR: r = b > 31 ? 0 : a >> b; break;
        case OP_EQ: r = a == b; break;
        case OP_NE: r = a != b; break;
        case OP_LT: r = a < b; break;
        case OP_LE: r = a <= b; break;
        case OP_GT: r = a > b; break;
        case OP_GE: r = a >= b; break;
        default: return false;
        }
        st[--sp - 1] = r;
    }
    if (sp != 1)
        return false;
    *out = st[0];
    return true;
}

bool expr_eval(const expr_t *e, cpu_t *c, uint32_t *v)
{
    return run(e, e->n, c, v);
}

bool expr_place(const expr_t *e, cpu_t *c, expr_place_t *p)
{
    if (e->n == 1 && e->ops[0].op == OP_REG) {
        p->reg = true;
        p->id = (int)e->ops[0].v;
        return true;
    }
    if (e->n < 2 || e->ops[e->n - 1].op != OP_LOAD)
        return false;
    p->reg = false;
    p->size = e->ops[e->n - 1].size;
    return run(e, e->n - 1, c, &p->addr);
}
