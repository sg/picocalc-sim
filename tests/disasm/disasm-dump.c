// Disassembles Thumb code in objdump's layout, for ci/disasm-test.sh and tests/disasm/objdump-check.py.
//   disasm-dump [--v6m] FILE                   the file's bytes, from address 0
//   disasm-dump [--v6m] --gen SET [--emit OUT] a generated set of encodings, optionally also written
//                                              to OUT for objdump
//   disasm-dump --cases FILE                   checks each line's instruction against its text
// The sets are all16 (every 16-bit encoding), random32 (pseudo-random 32-bit encodings) and it (IT
// instructions followed by the instructions in their blocks). A line of a cases file is the
// architecture (v8m or v6m), the address, the halfwords and the expected text, separated by tabs.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "disasm.h"

static uint32_t rng = 0x2545f491u;

static uint32_t next(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static size_t put16(unsigned char *buf, size_t n, uint16_t hw)
{
    buf[n] = hw & 0xff;
    buf[n + 1] = hw >> 8;
    return n + 2;
}

static size_t generate(const char *set, unsigned char *buf)
{
    size_t n = 0;
    if (strcmp(set, "all16") == 0) {
        for (uint32_t hw = 0; hw < 0xe800; hw++)
            n = put16(buf, n, (uint16_t)hw);
    } else if (strcmp(set, "random32") == 0) {
        for (int i = 0; i < 200000; i++) {
            n = put16(buf, n, (uint16_t)(0xe800 + next() % 0x1800));
            n = put16(buf, n, (uint16_t)next());
        }
    } else if (strcmp(set, "it") == 0) {
        for (int i = 0; i < 20000; i++) {
            n = put16(buf, n, (uint16_t)(0xbf00 | (next() % 15) << 4 | (1 + next() % 15)));
            for (int j = 0; j < 4; j++) {
                if (next() & 1) {
                    n = put16(buf, n, (uint16_t)(next() % 0xe800));
                } else {
                    n = put16(buf, n, (uint16_t)(0xe800 + next() % 0x1800));
                    n = put16(buf, n, (uint16_t)next());
                }
            }
        }
    } else {
        return 0;
    }
    return n;
}

static void format(char *out, size_t len, const disasm_insn_t *in)
{
    if (in->undefined)
        snprintf(out, len, "@ %s", in->comment);
    else if (in->comment[0])
        snprintf(out, len, "%s\t@ %s", in->text, in->comment);
    else
        snprintf(out, len, "%s", in->text);
}

static int check_cases(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        return 1;
    }
    char line[512];
    int total = 0, failed = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char *arch = strtok(line, "\t"), *addr = strtok(NULL, "\t"), *raw = strtok(NULL, "\t");
        char *expected = strtok(NULL, "");
        if (!arch || !addr || !raw || !expected)
            continue;
        unsigned hw1 = 0, hw2 = 0;
        sscanf(raw, "%x %x", &hw1, &hw2);
        disasm_insn_t in;
        uint8_t it = 0;
        disasm_thumb((uint32_t)strtoul(addr, NULL, 16), (uint16_t)hw1, (uint16_t)hw2,
                     strcmp(arch, "v6m") == 0 ? DISASM_V6M : 0, &it, &in);
        char got[256];
        format(got, sizeof got, &in);
        total++;
        if (strcmp(got, expected) != 0) {
            if (++failed <= 50)
                printf("FAIL %s %s %s\n  expected %s\n  got      %s\n", arch, addr, raw, expected, got);
        }
    }
    fclose(f);
    printf("%d cases, %d failed\n", total, failed);
    return failed ? 1 : 0;
}

int main(int argc, char **argv)
{
    unsigned flags = 0;
    const char *set = NULL, *emit = NULL, *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--v6m") == 0)
            flags |= DISASM_V6M;
        else if (strcmp(argv[i], "--gen") == 0 && i + 1 < argc)
            set = argv[++i];
        else if (strcmp(argv[i], "--emit") == 0 && i + 1 < argc)
            emit = argv[++i];
        else if (strcmp(argv[i], "--cases") == 0 && i + 1 < argc)
            return check_cases(argv[++i]);
        else
            path = argv[i];
    }
    static unsigned char buf[1 << 22];
    size_t n;
    if (set) {
        n = generate(set, buf);
        if (n == 0) {
            fprintf(stderr, "unknown set %s\n", set);
            return 2;
        }
        if (emit) {
            FILE *f = fopen(emit, "wb");
            if (!f || fwrite(buf, 1, n, f) != n) {
                perror(emit);
                return 1;
            }
            fclose(f);
        }
    } else if (path) {
        FILE *f = fopen(path, "rb");
        if (!f) {
            perror(path);
            return 1;
        }
        n = fread(buf, 1, sizeof buf, f);
        fclose(f);
    } else {
        fprintf(stderr, "usage: disasm-dump [--v6m] FILE | [--v6m] --gen all16|random32|it [--emit OUT] | "
                        "--cases FILE\n");
        return 2;
    }
    uint8_t it = 0;
    for (size_t off = 0; off + 2 <= n;) {
        uint16_t hw1 = (uint16_t)(buf[off] | buf[off + 1] << 8);
        if (disasm_is_32bit(hw1) && off + 4 > n)
            break;
        uint16_t hw2 = disasm_is_32bit(hw1) ? (uint16_t)(buf[off + 2] | buf[off + 3] << 8) : 0;
        disasm_insn_t in;
        unsigned len = disasm_thumb((uint32_t)off, hw1, hw2, flags, &it, &in);
        char raw[16], text[256];
        if (len == 4)
            snprintf(raw, sizeof raw, "%04x %04x", hw1, hw2);
        else
            snprintf(raw, sizeof raw, "%04x", hw1);
        format(text, sizeof text, &in);
        printf("%lx\t%s\t%s\n", (unsigned long)off, raw, text);
        off += len;
    }
    return 0;
}
