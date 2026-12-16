// picocalc-sim-mkcard: builds an SD card image for the simulator, laid out the way a PC formats a
// real card (MBR, one FAT32 partition) and filled from host directories.

#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>

#include "cardimg.h"

static void warn(const char *msg)
{
    fprintf(stderr, "mkcard: %s\n", msg);
}

static void usage(void)
{
    fprintf(stderr,
            "usage: picocalc-sim-mkcard IMAGE [-s MB] [-l LABEL] [DIR...]\n"
            "\n"
            "Creates IMAGE as an MBR-partitioned FAT32 card of MB megabytes (default 512)\n"
            "and copies the contents of each DIR into its root. An existing IMAGE is replaced.\n");
}

int main(int argc, char **argv)
{
    unsigned size_mb = 512;
    const char *label = "PICOCALC";
    int opt;
    // getopt_long lets options follow IMAGE, as the usage shows, even where getopt stops at the
    // first operand (MinGW, BSD).
    static const struct option no_long_opts[] = {{0}};
    while ((opt = getopt_long(argc, argv, "s:l:h", no_long_opts, NULL)) != -1) {
        switch (opt) {
        case 's':
            size_mb = (unsigned)strtoul(optarg, NULL, 10);
            break;
        case 'l':
            label = optarg;
            break;
        default:
            usage();
            return opt == 'h' ? 0 : 2;
        }
    }
    if (optind >= argc) {
        usage();
        return 2;
    }
    if (size_mb < 64) {
        fprintf(stderr, "mkcard: FAT32 needs at least 64 MB\n");
        return 2;
    }
    const char *path = argv[optind];

    // Each problem is reported as it is met, and copying goes on past it.
    cardimg_set_warn(warn);
    char err[1024] = "";
    if (!cardimg_create(path, size_mb, label, err, sizeof(err)))
        return 1;
    int rc = 0;
    for (int i = optind + 1; i < argc; i++)
        if (!cardimg_add_contents(argv[i], "/", err, sizeof(err)))
            rc = 1;
    if (!cardimg_close(err, sizeof(err)))
        return 1;
    int files, dirs;
    cardimg_counts(&files, &dirs);
    printf("%s: %u MB FAT32, %d files in %d directories\n", path, size_mb, files, dirs);
    return rc;
}
