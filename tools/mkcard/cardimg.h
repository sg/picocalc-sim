#pragma once

// The FAT volume on an SD card image, through FatFs, for picocalc-sim-mkcard and the window's SD
// card files. One image is open at a time, as FatFs is built here for a single volume. Paths on
// the card are UTF-8 and start at its root, such as "/apps/lua". Functions that fail say why in
// err.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[256];
    bool dir;
    uint64_t size;
    // 0 when the card holds no date for it.
    time_t mtime;
} cardimg_entry_t;

typedef struct {
    uint64_t total, free;
    char label[40];
    // 12, 16 or 32.
    int fat_bits;
} cardimg_info_t;

// Where each problem met while copying many files goes, as copying goes on past them; NULL for
// none. The first problem is also in the err of the call that met it.
void cardimg_set_warn(void (*warn)(const char *msg));

bool cardimg_open(const char *path, bool writable, char *err, size_t errlen);
// A new image of size_mb, formatted as an MBR-partitioned FAT32 card as a PC formats one, and left
// open for writing; it is written beside path and takes path's place only at cardimg_close.
bool cardimg_create(const char *path, unsigned size_mb, const char *label, char *err, size_t errlen);
// False if a new image could not take its place.
bool cardimg_close(char *err, size_t errlen);
bool cardimg_is_open(void);
// Reads the volume afresh, as what something else wrote to the image since may not be in what
// FatFs has kept.
bool cardimg_reload(char *err, size_t errlen);
bool cardimg_info(cardimg_info_t *info);
// What a folder holds, folders first and then by name, in an array to free(); -1 on failure.
int cardimg_list(const char *dir, cardimg_entry_t **entries, char *err, size_t errlen);
// A file or folder (with all it holds) from the card to host_path.
bool cardimg_extract(const char *card_path, const char *host_path, char *err, size_t errlen);
// A host file or folder (with all it holds) into card_dir, under its own name.
bool cardimg_add(const char *host_path, const char *card_dir, char *err, size_t errlen);
// What a host folder holds, into card_dir.
bool cardimg_add_contents(const char *host_dir, const char *card_dir, char *err, size_t errlen);
bool cardimg_mkdir(const char *card_path, char *err, size_t errlen);
// A file, or a folder with all it holds.
bool cardimg_remove(const char *card_path, char *err, size_t errlen);
bool cardimg_rename(const char *from, const char *to, char *err, size_t errlen);
// Files and folders copied to or from the card since the image was opened or created.
void cardimg_counts(int *files, int *dirs);

#ifdef __cplusplus
}
#endif
