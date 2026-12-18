#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
#ifdef _WIN32
#include <direct.h>
#endif

#include "ff.h"
#include "diskio.h"
#include "cardimg.h"
#include "walk.h"

static FILE *img;
static LBA_t img_sectors;
static bool img_writable;
static FATFS fs;
// A new image is written here, and renamed to final_path when it is closed.
static char tmp_path[4096], final_path[4096];
static int files_copied, dirs_made;
static void (*warn_fn)(const char *msg);

DSTATUS disk_status(BYTE pdrv)
{
    if (pdrv || !img)
        return STA_NOINIT;
    return img_writable ? 0 : STA_PROTECT;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    return disk_status(pdrv);
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv || !img)
        return RES_NOTRDY;
    if (fseeko(img, (off_t)sector * 512, SEEK_SET) || fread(buff, 512, count, img) != count)
        return RES_ERROR;
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv || !img)
        return RES_NOTRDY;
    if (!img_writable)
        return RES_WRPRT;
    if (fseeko(img, (off_t)sector * 512, SEEK_SET) || fwrite(buff, 512, count, img) != count)
        return RES_ERROR;
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    if (pdrv || !img)
        return RES_NOTRDY;
    switch (cmd) {
    case CTRL_SYNC:
        return fflush(img) ? RES_ERROR : RES_OK;
    case GET_SECTOR_COUNT:
        *(LBA_t *)buff = img_sectors;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = 512;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    }
    return RES_PARERR;
}

static DWORD fat_time(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    if (tm.tm_year < 80)
        return (DWORD)1 << 21 | (DWORD)1 << 16;
    return (DWORD)(tm.tm_year - 80) << 25 | (DWORD)(tm.tm_mon + 1) << 21 | (DWORD)tm.tm_mday << 16 |
           (DWORD)tm.tm_hour << 11 | (DWORD)tm.tm_min << 5 | (DWORD)(tm.tm_sec / 2);
}

// 0 for no date, which firmware without a clock writes.
static time_t host_time(WORD fdate, WORD ftime)
{
    if (fdate == 0)
        return 0;
    struct tm tm = {0};
    tm.tm_year = (fdate >> 9) + 80;
    tm.tm_mon = ((fdate >> 5) & 15) - 1;
    tm.tm_mday = fdate & 31;
    tm.tm_hour = ftime >> 11;
    tm.tm_min = (ftime >> 5) & 63;
    tm.tm_sec = (ftime & 31) * 2;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

DWORD get_fattime(void)
{
    return fat_time(time(NULL));
}

static const char *fr_text(FRESULT fr)
{
    switch (fr) {
    case FR_DISK_ERR: return "the image could not be read or written";
    case FR_NO_FILE: return "there is no such file";
    case FR_NO_PATH: return "there is no such folder";
    case FR_INVALID_NAME:
    // FatFs takes what comes before a colon for the number of a drive.
    case FR_INVALID_DRIVE: return "the name is not one FAT allows";
    case FR_DENIED: return "the card is full, or the folder is";
    case FR_EXIST: return "something of that name is already there";
    case FR_WRITE_PROTECTED: return "the image is open only for reading";
    case FR_NOT_ENABLED:
    case FR_NO_FILESYSTEM: return "the image has no FAT volume";
    default: return "FatFs could not do it";
    }
}

static bool fail(char *err, size_t errlen, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static bool fail(char *err, size_t errlen, const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (err && errlen && !*err)
        snprintf(err, errlen, "%s", msg);
    if (warn_fn)
        warn_fn(msg);
    return false;
}

void cardimg_set_warn(void (*warn)(const char *msg))
{
    warn_fn = warn;
}

static const char *base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            b = p + 1;
    return b;
}

static void join(char *out, size_t len, const char *dir, const char *name)
{
    size_t n = strlen(dir);
    snprintf(out, len, "%s%s%s", dir, n && (dir[n - 1] == '/' || dir[n - 1] == '\\') ? "" : "/", name);
}

// Drops a new image that could not be made.
static void abandon(void)
{
    if (img) {
        f_unmount("");
        fclose(img);
        img = NULL;
    }
    if (tmp_path[0])
        remove(tmp_path);
    tmp_path[0] = 0;
}

static bool open_file(const char *path, const char *mode, bool writable, char *err, size_t errlen)
{
    img = fopen(path, mode);
    if (!img)
        return fail(err, errlen, "%s: %s", path, strerror(errno));
    // A buffer could hold sectors from before the firmware's last write through its own descriptor.
    setvbuf(img, NULL, _IONBF, 0);
    img_writable = writable;
    files_copied = dirs_made = 0;
    return true;
}

bool cardimg_open(const char *path, bool writable, char *err, size_t errlen)
{
    cardimg_close(NULL, 0);
    if (!open_file(path, writable ? "r+b" : "rb", writable, err, errlen))
        return false;
    off_t size = fseeko(img, 0, SEEK_END) == 0 ? ftello(img) : -1;
    img_sectors = size > 0 ? (LBA_t)(size / 512) : 0;
    FRESULT fr = f_mount(&fs, "", 1);
    if (fr != FR_OK) {
        fclose(img);
        img = NULL;
        return fail(err, errlen, "%s: %s", path, fr_text(fr));
    }
    return true;
}

// FatFs keeps the label only in the root directory, while formatting tools also put it in the boot
// sector and its backup, and fsck.fat reports a card whose labels differ.
static void label_boot_sector(void)
{
    char label[34];
    if (f_getlabel("", label, NULL) != FR_OK)
        return;
    char field[11];
    memset(field, ' ', sizeof(field));
    const char *text = label[0] ? label : "NO NAME";
    memcpy(field, text, strnlen(text, sizeof(field)));
    BYTE vbr[512];
    LBA_t backup = 0;
    for (int copy = 0; copy < 2; copy++) {
        LBA_t sector = fs.volbase + (copy ? backup : 0);
        if (disk_read(0, vbr, sector, 1) != RES_OK)
            return;
        if (!copy)
            backup = (LBA_t)(vbr[50] | vbr[51] << 8);
        memcpy(vbr + 71, field, sizeof(field));
        if (disk_write(0, vbr, sector, 1) != RES_OK || !backup)
            return;
    }
}

bool cardimg_create(const char *path, unsigned size_mb, const char *label, char *err, size_t errlen)
{
    cardimg_close(NULL, 0);
    // FAT32 needs at least 65525 clusters, which FatFs cannot fit below about 64 MB.
    if (size_mb < 64)
        return fail(err, errlen, "FAT32 needs at least 64 MB");
    snprintf(final_path, sizeof(final_path), "%s", path);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (!open_file(tmp_path, "w+b", true, err, errlen))
        return false;
    img_sectors = (LBA_t)size_mb * 2048;
    if (ftruncate(fileno(img), (off_t)img_sectors * 512) != 0) {
        fail(err, errlen, "cannot size %s: %s", tmp_path, strerror(errno));
        abandon();
        return false;
    }
    static BYTE work[FF_MAX_SS * 64];
    MKFS_PARM parm = {FM_FAT32, 2, 0, 0, 0};
    FRESULT fr = f_mkfs("", &parm, work, sizeof(work));
    if (fr == FR_OK)
        fr = f_mount(&fs, "", 1);
    if (fr != FR_OK) {
        fail(err, errlen, "formatting %s failed: %s", path, fr_text(fr));
        abandon();
        return false;
    }
    f_setlabel(label);
    label_boot_sector();
    return true;
}

bool cardimg_close(char *err, size_t errlen)
{
    if (!img)
        return true;
    f_unmount("");
    bool ok = fclose(img) == 0;
    img = NULL;
    if (ok && tmp_path[0]) {
#ifdef _WIN32
        // Windows will not rename onto an existing file.
        remove(final_path);
#endif
        ok = rename(tmp_path, final_path) == 0;
    }
    if (!ok) {
        fail(err, errlen, "cannot finish %s: %s", tmp_path[0] ? final_path : "the image", strerror(errno));
        if (tmp_path[0])
            remove(tmp_path);
    }
    tmp_path[0] = 0;
    return ok;
}

bool cardimg_is_open(void)
{
    return img != NULL;
}

bool cardimg_reload(char *err, size_t errlen)
{
    if (!img)
        return fail(err, errlen, "no image is open");
    f_unmount("");
    FRESULT fr = f_mount(&fs, "", 1);
    return fr == FR_OK || fail(err, errlen, "%s", fr_text(fr));
}

bool cardimg_info(cardimg_info_t *info)
{
    memset(info, 0, sizeof(*info));
    if (!img)
        return false;
    DWORD free_clusters = 0;
    FATFS *f;
    if (f_getfree("", &free_clusters, &f) != FR_OK)
        return false;
    uint64_t cluster = (uint64_t)fs.csize * 512;
    info->total = (uint64_t)(fs.n_fatent - 2) * cluster;
    info->free = (uint64_t)free_clusters * cluster;
    info->fat_bits = fs.fs_type == FS_FAT12 ? 12 : fs.fs_type == FS_FAT16 ? 16 : 32;
    f_getlabel("", info->label, NULL);
    return true;
}

static int entry_order(const void *a, const void *b)
{
    const cardimg_entry_t *x = a, *y = b;
    if (x->dir != y->dir)
        return x->dir ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

int cardimg_list(const char *dir, cardimg_entry_t **entries, char *err, size_t errlen)
{
    *entries = NULL;
    DIR d;
    FRESULT fr = f_opendir(&d, dir);
    if (fr != FR_OK) {
        fail(err, errlen, "%s: %s", dir, fr_text(fr));
        return -1;
    }
    int n = 0, cap = 0;
    FILINFO fno;
    while ((fr = f_readdir(&d, &fno)) == FR_OK && fno.fname[0]) {
        if (n == cap) {
            cap = cap ? 2 * cap : 64;
            cardimg_entry_t *grown = realloc(*entries, (size_t)cap * sizeof(**entries));
            if (!grown)
                break;
            *entries = grown;
        }
        cardimg_entry_t *e = &(*entries)[n++];
        snprintf(e->name, sizeof(e->name), "%s", fno.fname);
        e->dir = (fno.fattrib & AM_DIR) != 0;
        e->size = fno.fsize;
        e->mtime = host_time(fno.fdate, fno.ftime);
    }
    f_closedir(&d);
    if (fr != FR_OK) {
        free(*entries);
        *entries = NULL;
        fail(err, errlen, "%s: %s", dir, fr_text(fr));
        return -1;
    }
    qsort(*entries, (size_t)n, sizeof(**entries), entry_order);
    return n;
}

static void set_card_time(const char *card_path, time_t mtime)
{
    FILINFO fno;
    DWORD t = fat_time(mtime);
    fno.fdate = (WORD)(t >> 16);
    fno.ftime = (WORD)t;
    f_utime(card_path, &fno);
}

static int host_mkdir(const char *path)
{
#ifdef _WIN32
    return _mkdir(path);
#else
    return mkdir(path, 0755);
#endif
}

static bool extract_file(const char *card_path, const char *host_path, time_t mtime, char *err, size_t errlen)
{
    FIL in;
    FRESULT fr = f_open(&in, card_path, FA_READ);
    if (fr != FR_OK)
        return fail(err, errlen, "%s: %s", card_path, fr_text(fr));
    FILE *out = fopen(host_path, "wb");
    if (!out) {
        f_close(&in);
        return fail(err, errlen, "%s: %s", host_path, strerror(errno));
    }
    static char buf[65536];
    UINT n;
    bool ok = true;
    while ((fr = f_read(&in, buf, sizeof(buf), &n)) == FR_OK && n)
        if (fwrite(buf, 1, n, out) != n) {
            ok = fail(err, errlen, "%s: %s", host_path, strerror(errno));
            break;
        }
    if (fr != FR_OK)
        ok = fail(err, errlen, "%s: %s", card_path, fr_text(fr));
    f_close(&in);
    if (fclose(out) != 0 && ok)
        ok = fail(err, errlen, "%s: %s", host_path, strerror(errno));
    if (ok && mtime) {
        struct utimbuf t = {mtime, mtime};
        utime(host_path, &t);
    }
    files_copied += ok;
    return ok;
}

bool cardimg_extract(const char *card_path, const char *host_path, char *err, size_t errlen)
{
    // FatFs has no entry for the root folder to stat, nor a time for it.
    bool root = !card_path[0] || !strcmp(card_path, "/");
    FILINFO fno;
    FRESULT fr = root ? FR_OK : f_stat(card_path, &fno);
    if (fr != FR_OK)
        return fail(err, errlen, "%s: %s", card_path, fr_text(fr));
    time_t mtime = root ? 0 : host_time(fno.fdate, fno.ftime);
    if (!root && !(fno.fattrib & AM_DIR))
        return extract_file(card_path, host_path, mtime, err, errlen);
    if (host_mkdir(host_path) == 0)
        dirs_made++;
    else if (errno != EEXIST)
        return fail(err, errlen, "%s: %s", host_path, strerror(errno));
    cardimg_entry_t *entries;
    int n = cardimg_list(card_path, &entries, err, errlen);
    if (n < 0)
        return false;
    bool ok = true;
    for (int i = 0; i < n; i++) {
        char from[1024], to[4096];
        join(from, sizeof(from), card_path, entries[i].name);
        join(to, sizeof(to), host_path, entries[i].name);
        if (!cardimg_extract(from, to, err, errlen))
            ok = false;
    }
    free(entries);
    if (mtime) {
        struct utimbuf t = {mtime, mtime};
        utime(host_path, &t);
    }
    return ok;
}

static bool copy_file(const char *host_path, const char *card_path, time_t mtime, char *err, size_t errlen)
{
    FILE *in = fopen(host_path, "rb");
    if (!in)
        return fail(err, errlen, "%s: %s", host_path, strerror(errno));
    FIL out;
    FRESULT fr = f_open(&out, card_path, FA_WRITE | FA_CREATE_ALWAYS);
    if (fr != FR_OK) {
        fclose(in);
        return fail(err, errlen, "cannot write %s on the card: %s", card_path, fr_text(fr));
    }
    static char buf[65536];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        UINT written;
        fr = f_write(&out, buf, (UINT)n, &written);
        if (fr != FR_OK || written != n) {
            ok = fail(err, errlen, "writing %s on the card failed: %s", card_path,
                      fr == FR_OK ? "the card is full" : fr_text(fr));
            break;
        }
    }
    f_close(&out);
    fclose(in);
    if (!ok) {
        f_unlink(card_path);
        return false;
    }
    set_card_time(card_path, mtime);
    files_copied++;
    return true;
}

static bool make_dir(const char *card_path, char *err, size_t errlen)
{
    FRESULT fr = f_mkdir(card_path);
    if (fr != FR_OK && fr != FR_EXIST)
        return fail(err, errlen, "cannot make %s on the card: %s", card_path, fr_text(fr));
    dirs_made += fr == FR_OK;
    return true;
}

typedef struct {
    char *err;
    size_t errlen;
    bool ok;
    const char *card_dir;
} copy_ctx;

static int copy_entry(void *ctx, walk_event_t event, const char *host_path, const char *rel_path, time_t mtime)
{
    copy_ctx *c = ctx;
    char card_path[4096];
    snprintf(card_path, sizeof(card_path), "%s%s", strcmp(c->card_dir, "/") ? c->card_dir : "", rel_path);
    switch (event) {
    case WALK_FILE:
        if (!copy_file(host_path, card_path, mtime, c->err, c->errlen))
            c->ok = false;
        return 0;
    case WALK_DIR_ENTER:
        if (make_dir(card_path, c->err, c->errlen))
            return 0;
        c->ok = false;
        return -1;
    case WALK_DIR_LEAVE:
        set_card_time(card_path, mtime);
        return 0;
    case WALK_ERROR:
        c->ok = fail(c->err, c->errlen, "%s: %s", host_path, strerror(errno));
        return 0;
    }
    return 0;
}

bool cardimg_add_contents(const char *host_dir, const char *card_dir, char *err, size_t errlen)
{
    copy_ctx c = {err, errlen, true, card_dir};
    walk_tree(host_dir, "", copy_entry, &c);
    return c.ok;
}

bool cardimg_add(const char *host_path, const char *card_dir, char *err, size_t errlen)
{
    struct stat st;
    if (stat(host_path, &st) != 0)
        return fail(err, errlen, "%s: %s", host_path, strerror(errno));
    char card_path[4096];
    join(card_path, sizeof(card_path), card_dir, base_name(host_path));
    if (!S_ISDIR(st.st_mode))
        return copy_file(host_path, card_path, st.st_mtime, err, errlen);
    if (!make_dir(card_path, err, errlen))
        return false;
    bool ok = cardimg_add_contents(host_path, card_path, err, errlen);
    set_card_time(card_path, st.st_mtime);
    return ok;
}

bool cardimg_mkdir(const char *card_path, char *err, size_t errlen)
{
    FRESULT fr = f_mkdir(card_path);
    return fr == FR_OK || fail(err, errlen, "cannot make %s: %s", card_path, fr_text(fr));
}

bool cardimg_remove(const char *card_path, char *err, size_t errlen)
{
    FILINFO fno;
    FRESULT fr = f_stat(card_path, &fno);
    if (fr == FR_OK && (fno.fattrib & AM_DIR)) {
        cardimg_entry_t *entries;
        int n = cardimg_list(card_path, &entries, err, errlen);
        if (n < 0)
            return false;
        for (int i = 0; i < n; i++) {
            char path[1024];
            join(path, sizeof(path), card_path, entries[i].name);
            if (!cardimg_remove(path, err, errlen)) {
                free(entries);
                return false;
            }
        }
        free(entries);
    }
    // A read-only file is one the user can still delete from a PC.
    if (fr == FR_OK && (fno.fattrib & AM_RDO))
        f_chmod(card_path, 0, AM_RDO);
    if (fr == FR_OK)
        fr = f_unlink(card_path);
    return fr == FR_OK || fail(err, errlen, "cannot delete %s: %s", card_path, fr_text(fr));
}

bool cardimg_rename(const char *from, const char *to, char *err, size_t errlen)
{
    FRESULT fr = f_rename(from, to);
    return fr == FR_OK || fail(err, errlen, "cannot rename %s: %s", from, fr_text(fr));
}

void cardimg_counts(int *files, int *dirs)
{
    *files = files_copied;
    *dirs = dirs_made;
}
