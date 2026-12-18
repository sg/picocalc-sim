// Checks the card image code that picocalc-sim-mkcard and the window's SD card files share: making
// an image from a folder, then listing, copying out, adding, renaming and deleting on it.
//   picocalc-sim-cardimg-test WORK_DIR

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <utime.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir(path, mode) _mkdir(path)
#endif

#include "cardimg.h"

static int failures;
static char work[1024];

static void check(bool ok, const char *what, const char *err)
{
    printf("%-58s %s%s%s\n", what, ok ? "ok" : "FAILED", err && *err && !ok ? ": " : "", ok ? "" : err ? err : "");
    failures += !ok;
}

static const char *at(const char *fmt, ...)
{
    static char paths[4][1300];
    static int next;
    char rel[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(rel, sizeof(rel), fmt, ap);
    va_end(ap);
    char *p = paths[next++ % 4];
    snprintf(p, sizeof(paths[0]), "%s/%s", work, rel);
    return p;
}

static void write_file(const char *path, const char *text, time_t mtime)
{
    FILE *f = fopen(path, "wb");
    fputs(text, f);
    fclose(f);
    if (mtime) {
        struct utimbuf t = {mtime, mtime};
        utime(path, &t);
    }
}

static bool same_file(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    bool same = fa && fb;
    while (same) {
        int ca = fgetc(fa), cb = fgetc(fb);
        same = ca == cb;
        if (ca == EOF)
            break;
    }
    if (fa)
        fclose(fa);
    if (fb)
        fclose(fb);
    return same;
}

static time_t mtime_of(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? st.st_mtime : -1;
}

static int find(cardimg_entry_t *e, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(e[i].name, name))
            return i;
    return -1;
}

// Whether the boot sector of the image's first partition, and its backup, hold the label padded to
// 11 characters, as tools that read the label from there (fsck.fat, older systems) expect.
static bool boot_sector_label(const char *path, const char *want)
{
    unsigned char mbr[512], vbr[512];
    char padded[12];
    snprintf(padded, sizeof(padded), "%-11s", want);
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    bool ok = fread(mbr, 1, 512, f) == 512;
    long start = (long)mbr[454] | (long)mbr[455] << 8 | (long)mbr[456] << 16 | (long)mbr[457] << 24;
    long backup = 0;
    for (int copy = 0; ok && copy < 2; copy++) {
        ok = fseek(f, (start + (copy ? backup : 0)) * 512, SEEK_SET) == 0 && fread(vbr, 1, 512, f) == 512 &&
             !memcmp(vbr + 71, padded, 11);
        backup = vbr[50] | vbr[51] << 8;
        ok = ok && backup;
    }
    fclose(f);
    return ok;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: picocalc-sim-cardimg-test WORK_DIR\n");
        return 2;
    }
    snprintf(work, sizeof(work), "%s", argv[1]);
    char err[1024] = "";

    // An even second, as FAT keeps times to two seconds.
    struct tm tm = {.tm_year = 124, .tm_mon = 2, .tm_mday = 5, .tm_hour = 10, .tm_min = 20, .tm_sec = 30, .tm_isdst = -1};
    time_t old = mktime(&tm);
    mkdir(at("src"), 0755);
    mkdir(at("src/apps"), 0755);
    mkdir(at("src/apps/lua"), 0755);
    mkdir(at("src/empty"), 0755);
    mkdir(at("src/A Long Folder Name"), 0755);
    write_file(at("src/hello.txt"), "hello\n", old);
    write_file(at("src/apps/lua/a.lua"), "print(1)\n", 0);
    write_file(at("src/A Long Folder Name/notes for later.txt"), "notes\n", 0);
    FILE *big = fopen(at("src/apps/big.bin"), "wb");
    for (int i = 0; i < 300000; i++)
        fputc((int)(((unsigned)i * 7919u) >> 3), big);
    fclose(big);

    check(!cardimg_create(at("small.img"), 32, "X", err, sizeof(err)), "an image below 64 MB is refused", NULL);
    err[0] = 0;
    bool ok = cardimg_create(at("card.img"), 64, "TESTCARD", err, sizeof(err)) &&
              cardimg_add_contents(at("src"), "/", err, sizeof(err)) && cardimg_close(err, sizeof(err));
    check(ok, "a 64 MB image is made from a folder", err);
    int files, dirs;
    cardimg_counts(&files, &dirs);
    check(files == 4 && dirs == 4, "it holds 4 files in 4 folders", NULL);
    check(mtime_of(at("card.img.tmp")) == -1, "no .tmp file is left beside it", NULL);
    check(boot_sector_label(at("card.img"), "TESTCARD"), "the boot sector and its backup hold the label", NULL);

    ok = cardimg_open(at("card.img"), true, err, sizeof(err));
    check(ok, "the image opens", err);
    cardimg_info_t info;
    check(cardimg_info(&info) && info.fat_bits == 32 && !strcmp(info.label, "TESTCARD") &&
              info.total > 60u * 1024 * 1024 && info.free < info.total,
          "it is FAT32, labelled TESTCARD", NULL);

    cardimg_entry_t *e;
    int n = cardimg_list("/", &e, err, sizeof(err));
    check(n == 4 && e[0].dir && e[1].dir && e[2].dir && !e[3].dir, "the root lists folders, then files", err);
    int h = n > 0 ? find(e, n, "hello.txt") : -1;
    check(h >= 0 && e[h].size == 6 && e[h].mtime == old, "hello.txt keeps its size and time", NULL);
    check(n > 0 && find(e, n, "A Long Folder Name") >= 0, "a long folder name with spaces is kept", NULL);
    if (n > 0)
        free(e);
    check(cardimg_list("/nowhere", &e, err, sizeof(err)) < 0, "a missing folder cannot be listed", NULL);

    err[0] = 0;
    ok = cardimg_extract("/", at("out"), err, sizeof(err));
    check(ok, "the whole card is copied out", err);
    check(same_file(at("src/apps/big.bin"), at("out/apps/big.bin")) &&
              same_file(at("src/apps/lua/a.lua"), at("out/apps/lua/a.lua")) &&
              same_file(at("src/A Long Folder Name/notes for later.txt"), at("out/A Long Folder Name/notes for later.txt")),
          "what is copied out matches what went in", NULL);
    check(mtime_of(at("out/hello.txt")) == old, "a file copied out keeps its time", NULL);

    write_file(at("hello.txt"), "a longer hello\n", 0);
    ok = cardimg_add(at("hello.txt"), "/", err, sizeof(err)) && cardimg_add(at("src/apps"), "/empty", err, sizeof(err));
    check(ok, "a file replaces one of its name, and a folder goes in", err);
    n = cardimg_list("/", &e, err, sizeof(err));
    h = n > 0 ? find(e, n, "hello.txt") : -1;
    check(h >= 0 && e[h].size == 15, "hello.txt now holds the new text", NULL);
    if (n > 0)
        free(e);
    n = cardimg_list("/empty/apps/lua", &e, err, sizeof(err));
    check(n == 1 && !strcmp(e[0].name, "a.lua"), "the folder went in with what it holds", err);
    if (n > 0)
        free(e);

    // UTF-8 names on the card, as FatFs is built here for long names in UTF-8.
    const char *accented = "/Caf\xc3\xa9 programs";
    check(cardimg_mkdir(accented, err, sizeof(err)), "a folder with an accented name is made", err);
    err[0] = 0;
    check(!cardimg_mkdir(accented, err, sizeof(err)), "making it again is refused", NULL);
    err[0] = 0;
    check(!cardimg_mkdir("/a:b", err, sizeof(err)) && strstr(err, "not one FAT allows"),
          "a name with a colon is refused as FAT would", err);
    err[0] = 0;
    check(cardimg_rename("/hello.txt", "/Hello There.txt", err, sizeof(err)), "a file is renamed", err);
    err[0] = 0;
    check(!cardimg_rename("/hello.txt", "/x.txt", err, sizeof(err)), "renaming a missing file is refused", NULL);
    err[0] = 0;
    check(cardimg_remove("/apps", err, sizeof(err)), "a folder is deleted with what it holds", err);
    n = cardimg_list("/", &e, err, sizeof(err));
    check(n == 4 && find(e, n, "apps") < 0 && find(e, n, "Hello There.txt") >= 0 && find(e, n, accented + 1) >= 0,
          "the root lists what is left", err);
    if (n > 0)
        free(e);
    check(cardimg_close(err, sizeof(err)), "the image closes", err);

    ok = cardimg_open(at("card.img"), false, err, sizeof(err));
    check(ok, "the image opens only for reading", err);
    err[0] = 0;
    check(!cardimg_mkdir("/new", err, sizeof(err)) && strstr(err, "only for reading"),
          "then nothing can be written to it", err);
    cardimg_close(NULL, 0);

    err[0] = 0;
    ok = cardimg_create(at("card.img"), 64, "OTHER", err, sizeof(err)) && cardimg_close(err, sizeof(err)) &&
         cardimg_open(at("card.img"), false, err, sizeof(err)) && cardimg_info(&info) && !strcmp(info.label, "OTHER");
    check(ok, "a new image takes the place of an old one", err);
    n = cardimg_list("/", &e, err, sizeof(err));
    check(n == 0, "and is empty", err);
    cardimg_close(NULL, 0);

    err[0] = 0;
    ok = cardimg_create(at("lower.img"), 64, "my card", err, sizeof(err)) && cardimg_close(err, sizeof(err)) &&
         cardimg_open(at("lower.img"), false, err, sizeof(err)) && cardimg_info(&info) &&
         !strcmp(info.label, "MY CARD");
    cardimg_close(NULL, 0);
    check(ok && boot_sector_label(at("lower.img"), "MY CARD"),
          "a label in lower case is kept in upper case in the directory and the boot sector", err);

    printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
