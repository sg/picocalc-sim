#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "elf.h"

#define PT_LOAD 1
#define SHT_PROGBITS 1
#define SHT_SYMTAB 2
#define STT_OBJECT 1
#define STT_FUNC 2
#define EM_RISCV 243

struct elf_symbol {
    uint32_t addr, size, name;
    bool func;
    // Which of the names at one address to prefer, highest first: one with its own size, then a
    // global, then a weak one.
    uint8_t rank;
};

struct elf_fde {
    uint32_t start, end, cie, fde;
};

static bool read_at(FILE *f, uint32_t off, void *buf, size_t len)
{
    return fseek(f, (long)off, SEEK_SET) == 0 && fread(buf, 1, len, f) == len;
}

// Only 32-bit little-endian files, as Arm and RISC-V builds for the RP2040 and RP2350 are.
static FILE *open_elf(const char *path, uint8_t hdr[52])
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (!read_at(f, 0, hdr, 52) || memcmp(hdr, "\x7f" "ELF", 4) != 0 || hdr[4] != 1 || hdr[5] != 1) {
        fclose(f);
        return NULL;
    }
    return f;
}

bool elf_file(const char *path)
{
    uint8_t magic[4];
    FILE *f = fopen(path, "rb");
    bool yes = f && fread(magic, 1, 4, f) == 4 && memcmp(magic, "\x7f" "ELF", 4) == 0;
    if (f)
        fclose(f);
    return yes;
}

// Segments come in address order, so the page wanted is nearly always the last one made.
static uf2_block_t *page(uf2_file_t *out, size_t *cap, uint32_t base)
{
    for (size_t i = out->count; i-- > 0;)
        if (out->blocks[i].addr == base)
            return &out->blocks[i];
    if (out->count == *cap) {
        *cap = *cap ? *cap * 2 : 1024;
        out->blocks = realloc(out->blocks, *cap * sizeof(uf2_block_t));
    }
    uf2_block_t *b = &out->blocks[out->count++];
    memset(b, 0, sizeof(*b));
    b->addr = base;
    b->len = 256;
    return b;
}

static int by_addr(const void *a, const void *b)
{
    uint32_t x = ((const uf2_block_t *)a)->addr, y = ((const uf2_block_t *)b)->addr;
    return x < y ? -1 : x > y;
}

// The image type item of the block the RP2350 boot ROM looks for in an image's first 4 KB, as
// picotool reads it to choose the family.
static uint32_t image_family(const uf2_file_t *f, uint16_t machine)
{
    uint32_t start = f->blocks[0].addr;
    for (uint32_t a = start; a < start + 0x1000; a += 4) {
        uint32_t w;
        if (!uf2_read32(f, a, &w) || w != 0xffffded3u)
            continue;
        uint32_t p = a + 4;
        for (int n = 0; n < 32; n++) {
            uint32_t item;
            if (!uf2_read32(f, p, &item))
                break;
            uint32_t size = (item & 0x80) ? (item >> 8) & 0xffff : (item >> 8) & 0xff;
            if ((item & 0x7f) == 0x7f || !size)
                break;
            if ((item & 0xff) == 0x42) {
                uint32_t flags = item >> 16;
                if ((flags & 0xf) == 2)
                    return UF2_FAMILY_DATA;
                if (((flags >> 12) & 7) == 0)
                    return UF2_FAMILY_RP2040;
                if (((flags >> 8) & 7) == 1)
                    return UF2_FAMILY_RP2350_RISCV;
                return ((flags >> 4) & 3) == 1 ? UF2_FAMILY_RP2350_ARM_NS : UF2_FAMILY_RP2350_ARM_S;
            }
            p += size * 4;
        }
    }
    return machine == EM_RISCV ? UF2_FAMILY_RP2350_RISCV : UF2_FAMILY_RP2040;
}

bool elf_load(const char *path, uf2_file_t *out, char *err, size_t errlen)
{
    memset(out, 0, sizeof(*out));
    uint8_t h[52];
    FILE *f = open_elf(path, h);
    if (!f) {
        snprintf(err, errlen, "%s is not a 32-bit little-endian ELF file", path);
        return false;
    }
    uint32_t phoff = rd32le(h + 28);
    unsigned phentsize = rd16le(h + 42), phnum = rd16le(h + 44);
    uint16_t machine = rd16le(h + 18);
    size_t cap = 0;
    uint8_t *data = NULL;
    bool ok = phentsize >= 32;
    for (unsigned i = 0; ok && i < phnum; i++) {
        uint8_t ph[32];
        if (!read_at(f, phoff + i * phentsize, ph, sizeof(ph))) {
            ok = false;
            break;
        }
        uint32_t offset = rd32le(ph + 4), paddr = rd32le(ph + 12), filesz = rd32le(ph + 16);
        if (rd32le(ph) != PT_LOAD || !filesz)
            continue;
        bool flash = paddr >= XIP_BASE && paddr + filesz <= XIP_BASE + (16u << 20);
        bool ram = paddr >= 0x20000000u && paddr + filesz <= 0x20082000u;
        if (!flash && !ram) {
            snprintf(err, errlen, "%s has a segment at %08x, which is neither flash nor RAM", path, paddr);
            fclose(f);
            free(data);
            uf2_free(out);
            return false;
        }
        uint8_t *more = realloc(data, filesz);
        if (!more || !read_at(f, offset, more, filesz)) {
            data = more ? more : data;
            ok = false;
            break;
        }
        data = more;
        for (uint32_t done = 0; done < filesz;) {
            uint32_t addr = paddr + done, n = 256 - (addr & 255);
            if (n > filesz - done)
                n = filesz - done;
            memcpy(page(out, &cap, addr & ~255u)->data + (addr & 255), data + done, n);
            done += n;
        }
        if (ram)
            out->ram = true;
    }
    fclose(f);
    free(data);
    if (!ok || !out->count) {
        snprintf(err, errlen, ok ? "%s has nothing to load" : "%s is cut short", path);
        uf2_free(out);
        return false;
    }
    qsort(out->blocks, out->count, sizeof(uf2_block_t), by_addr);
    out->family = image_family(out, machine);
    for (size_t i = 0; i < out->count; i++)
        out->blocks[i].family = out->family;
    return true;
}

// Lookups go back from the end of the names at an address, so the preferred one sorts last; the
// name's offset settles the rest, so that the choice is the same whatever the C library's qsort.
static int by_symbol_addr(const void *a, const void *b)
{
    const struct elf_symbol *x = a, *y = b;
    if (x->addr != y->addr)
        return x->addr < y->addr ? -1 : 1;
    if (x->rank != y->rank)
        return x->rank < y->rank ? -1 : 1;
    return x->name < y->name ? -1 : x->name > y->name;
}

static int by_fde_start(const void *a, const void *b)
{
    uint32_t x = ((const struct elf_fde *)a)->start, y = ((const struct elf_fde *)b)->start;
    return x < y ? -1 : x > y;
}

// Keeps .debug_frame and an index of its FDEs by address, which ends at a 64-bit DWARF entry, as
// nothing built for these chips has one.
static void load_frames(FILE *f, const uint8_t h[52], elf_symbols_t *out)
{
    uint32_t shoff = rd32le(h + 32);
    unsigned shentsize = rd16le(h + 46), shnum = rd16le(h + 48), shstrndx = rd16le(h + 50);
    uint8_t strsh[40];
    if (shentsize < 40 || shstrndx >= shnum || !read_at(f, shoff + shstrndx * shentsize, strsh, sizeof(strsh)))
        return;
    uint32_t stroff = rd32le(strsh + 16), strsize = rd32le(strsh + 20);
    for (unsigned i = 0; i < shnum; i++) {
        uint8_t sh[40];
        char name[13];
        if (!read_at(f, shoff + i * shentsize, sh, sizeof(sh)) || rd32le(sh + 4) != SHT_PROGBITS ||
            rd32le(sh) + sizeof(name) > strsize || !read_at(f, stroff + rd32le(sh), name, sizeof(name)) ||
            memcmp(name, ".debug_frame", sizeof(name)) != 0)
            continue;
        uint32_t off = rd32le(sh + 16), size = rd32le(sh + 20);
        out->frame = malloc(size ? size : 1);
        if (!out->frame || !read_at(f, off, out->frame, size)) {
            free(out->frame);
            out->frame = NULL;
            return;
        }
        out->frame_len = size;
        size_t cap = 0;
        for (uint32_t at = 0; at + 16 <= size;) {
            uint32_t len = rd32le(out->frame + at), id = rd32le(out->frame + at + 4);
            if (len == 0xffffffffu || len < 12 || len > size - at - 4)
                break;
            uint32_t start = rd32le(out->frame + at + 8) & ~1u, range = rd32le(out->frame + at + 12);
            // The linker leaves the entry of a function it discarded at address 0, where it would
            // be taken for the boot ROM's code.
            if (id != 0xffffffffu && id <= size - 4 && start) {
                if (out->nfdes == cap) {
                    struct elf_fde *more = realloc(out->fdes, (cap ? cap * 2 : 256) * sizeof(*out->fdes));
                    if (!more)
                        break;
                    out->fdes = more;
                    cap = cap ? cap * 2 : 256;
                }
                out->fdes[out->nfdes++] = (struct elf_fde){start, start + range, id, at};
            }
            at += len + 4;
        }
        if (out->nfdes)
            qsort(out->fdes, out->nfdes, sizeof(*out->fdes), by_fde_start);
        return;
    }
}

bool elf_symbols_load(const char *path, elf_symbols_t *out)
{
    memset(out, 0, sizeof(*out));
    uint8_t h[52];
    FILE *f = open_elf(path, h);
    if (!f)
        return false;
    uint32_t shoff = rd32le(h + 32), stack_end[4] = {0};
    unsigned shentsize = rd16le(h + 46), shnum = rd16le(h + 48);
    for (unsigned i = 0; shentsize >= 40 && i < shnum; i++) {
        uint8_t sh[40], strsh[40];
        if (!read_at(f, shoff + i * shentsize, sh, sizeof(sh)))
            break;
        if (rd32le(sh + 4) != SHT_SYMTAB)
            continue;
        uint32_t off = rd32le(sh + 16), size = rd32le(sh + 20), link = rd32le(sh + 24);
        if (!read_at(f, shoff + link * shentsize, strsh, sizeof(strsh)))
            break;
        uint32_t stroff = rd32le(strsh + 16), strsize = rd32le(strsh + 20);
        uint8_t *table = malloc(size ? size : 1);
        out->names = malloc(strsize + 1);
        if (!table || !out->names || !read_at(f, off, table, size) || !read_at(f, stroff, out->names, strsize)) {
            free(table);
            break;
        }
        out->names[strsize] = 0;
        out->syms = malloc((size / 16 + 1) * sizeof(struct elf_symbol));
        for (uint32_t e = 0; out->syms && e + 16 <= size; e += 16) {
            const uint8_t *s = table + e;
            uint32_t name = rd32le(s), value = rd32le(s + 4), sz = rd32le(s + 8);
            unsigned type = s[12] & 0xf, bind = s[12] >> 4;
            // The linker script's own symbols have no type, so they are not among the names kept.
            static const char *const ends[] = {"__StackBottom", "__StackOneBottom", "__StackTop", "__StackOneTop"};
            for (int i = 0; i < 4 && name < strsize; i++)
                if (!strcmp(out->names + name, ends[i]))
                    stack_end[i] = value;
            // Functions written in assembly, as the SDK's exception handlers and float routines are,
            // often have no size.
            if ((type != STT_FUNC && type != STT_OBJECT) || (!sz && type != STT_FUNC) || name >= strsize ||
                !rd16le(s + 14))
                continue;
            // Thumb functions have bit 0 set in their address.
            if (type == STT_FUNC) {
                value &= ~1u;
                out->functions++;
            }
            uint8_t rank = (uint8_t)((sz ? 4 : 0) + (bind == 1 ? 2 : bind == 2 ? 1 : 0));
            out->syms[out->count++] = (struct elf_symbol){value, sz, name, type == STT_FUNC, rank};
        }
        free(table);
        break;
    }
    for (int core = 0; core < 2; core++)
        out->stack_bottom[core] = stack_end[core] != stack_end[2 + core] ? stack_end[core] : 0;
    if (out->functions)
        load_frames(f, h, out);
    fclose(f);
    if (!out->functions) {
        elf_symbols_free(out);
        return false;
    }
    qsort(out->syms, out->count, sizeof(struct elf_symbol), by_symbol_addr);
    // A function with no size runs to the next name, as GDB takes it, but not across a gap so long
    // that it more likely holds something else.
    for (size_t i = 0, next = 0; i < out->count; i++) {
        struct elf_symbol *e = &out->syms[i];
        if (e->size)
            continue;
        if (next <= i)
            next = i + 1;
        while (next < out->count && out->syms[next].addr == e->addr)
            next++;
        if (next < out->count && out->syms[next].addr - e->addr <= 0x1000)
            e->size = out->syms[next].addr - e->addr;
    }
    bool func;
    if (!elf_symbol_find(out, "main", &out->main_at, &out->main_size, &func) || !func)
        out->main_size = 0;
    return true;
}

void elf_symbols_free(elf_symbols_t *s)
{
    free(s->syms);
    free(s->names);
    free(s->frame);
    free(s->fdes);
    memset(s, 0, sizeof(*s));
}

// The symbol addr is in, of the kind asked for; NULL if none.
static const struct elf_symbol *containing(const elf_symbols_t *s, uint32_t addr, bool functions_only)
{
    if (!s || !s->count)
        return NULL;
    size_t lo = 0, hi = s->count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (s->syms[mid].addr <= addr)
            lo = mid + 1;
        else
            hi = mid;
    }
    // Aliases share an address with differing sizes, so a few before the nearest are looked at too.
    for (size_t i = lo; i-- > 0 && lo - i <= 8;) {
        const struct elf_symbol *e = &s->syms[i];
        if (addr - e->addr < e->size && (e->func || !functions_only))
            return e;
    }
    return NULL;
}

const char *elf_symbol_note(const elf_symbols_t *s, uint32_t addr, char *buf, size_t len)
{
    buf[0] = 0;
    addr &= ~1u;
    const struct elf_symbol *e = containing(s, addr, true);
    if (e && addr == e->addr)
        snprintf(buf, len, " (%s)", s->names + e->name);
    else if (e)
        snprintf(buf, len, " (%s+0x%x)", s->names + e->name, addr - e->addr);
    return buf;
}

const char *elf_symbol_at(const elf_symbols_t *s, uint32_t addr, uint32_t *offset)
{
    const struct elf_symbol *e = containing(s, addr, false);
    if (!e)
        return NULL;
    *offset = addr - e->addr;
    return s->names + e->name;
}

bool elf_symbol_find(const elf_symbols_t *s, const char *name, uint32_t *addr, uint32_t *size, bool *func)
{
    for (size_t i = 0; s && i < s->count; i++) {
        const struct elf_symbol *e = &s->syms[i];
        if (!strcmp(s->names + e->name, name)) {
            *addr = e->addr;
            *size = e->size;
            *func = e->func;
            return true;
        }
    }
    return false;
}

bool elf_function_at(const elf_symbols_t *s, uint32_t addr, uint32_t *start, uint32_t *size)
{
    const struct elf_symbol *e = containing(s, addr & ~1u, true);
    if (!e)
        return false;
    *start = e->addr;
    *size = e->size;
    return true;
}

const char *elf_function_name(const elf_symbols_t *s, uint32_t addr)
{
    const struct elf_symbol *e = containing(s, addr & ~1u, true);
    return e ? s->names + e->name : NULL;
}

bool elf_frame_entry(const elf_symbols_t *s, uint32_t addr, uint32_t *cie, uint32_t *fde)
{
    if (!s || !s->nfdes)
        return false;
    size_t lo = 0, hi = s->nfdes;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (s->fdes[mid].start <= addr)
            lo = mid + 1;
        else
            hi = mid;
    }
    // A few before the nearest, for an entry that covers more than the one after it starts at.
    for (size_t i = lo; i-- > 0 && lo - i <= 4;)
        if (addr - s->fdes[i].start < s->fdes[i].end - s->fdes[i].start) {
            *cie = s->fdes[i].cie;
            *fde = s->fdes[i].fde;
            return true;
        }
    return false;
}
