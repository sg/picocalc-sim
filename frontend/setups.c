#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "picocalc-sim/frontend.h"
#include "picocalc-sim/sim.h"

// debugger.ini: a [FIRMWARE] line for each firmware, most recently changed first, followed by the
// lines of its setup.

#define MAX_SETUPS 32

typedef struct {
    char *firmware;
    char **lines;
    int n;
} setup_t;

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = 0;
    return s;
}

static void file_path(char *path, size_t len, bool create_dir)
{
    picocalc_sim_data_path(path, len, "debugger.ini", create_dir);
}

static void add_line(setup_t *s, const char *line)
{
    s->lines = realloc(s->lines, (size_t)(s->n + 1) * sizeof(*s->lines));
    s->lines[s->n++] = strdup(line);
}

static int read_all(setup_t **out)
{
    char path[4096];
    file_path(path, sizeof(path), false);
    *out = NULL;
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    setup_t *all = NULL;
    int n = 0;
    char buf[2048];
    while (fgets(buf, sizeof(buf), f)) {
        char *s = trim(buf);
        size_t len = strlen(s);
        if (!*s || *s == '#')
            continue;
        if (s[0] == '[' && s[len - 1] == ']') {
            s[len - 1] = 0;
            all = realloc(all, (size_t)(n + 1) * sizeof(*all));
            all[n++] = (setup_t){strdup(s + 1), NULL, 0};
        } else if (n) {
            add_line(&all[n - 1], s);
        }
    }
    fclose(f);
    *out = all;
    return n;
}

void picocalc_sim_setup_free(char **lines, int n)
{
    for (int i = 0; i < n; i++)
        free(lines[i]);
    free(lines);
}

static void free_all(setup_t *all, int n)
{
    for (int i = 0; i < n; i++) {
        free(all[i].firmware);
        picocalc_sim_setup_free(all[i].lines, all[i].n);
    }
    free(all);
}

int picocalc_sim_setup_get(const char *firmware, char ***lines)
{
    setup_t *all;
    int n = read_all(&all), found = 0;
    *lines = NULL;
    for (int i = 0; i < n; i++)
        if (!strcmp(all[i].firmware, firmware)) {
            *lines = all[i].lines;
            found = all[i].n;
            all[i].lines = NULL;
            all[i].n = 0;
            break;
        }
    free_all(all, n);
    return found;
}

bool picocalc_sim_setup_put(const char *firmware, const char *const *lines, int count)
{
    setup_t *all;
    int n = read_all(&all);
    char path[4096];
    file_path(path, sizeof(path), true);
    char tmp[sizeof(path) + 8];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        picocalc_sim_log("cannot write %s: %s", tmp, strerror(errno));
        free_all(all, n);
        return false;
    }
    fputs("# The Debugger window's breakpoints, stops and watches for each firmware, under the ELF or\n"
          "# UF2 file it was debugged from: the commands that set the breakpoints and stops, and\n"
          "# \"show FORMAT EXPRESSION\" for each watch. picocalc-sim rewrites this file as they change,\n"
          "# keeping the 32 firmwares changed last, so comments added here are lost.\n",
          f);
    int kept = 0;
    if (count) {
        fprintf(f, "\n[%s]\n", firmware);
        for (int i = 0; i < count; i++)
            fprintf(f, "%s\n", lines[i]);
        kept++;
    }
    for (int i = 0; i < n && kept < MAX_SETUPS; i++) {
        if (!strcmp(all[i].firmware, firmware) || !all[i].n)
            continue;
        fprintf(f, "\n[%s]\n", all[i].firmware);
        for (int k = 0; k < all[i].n; k++)
            fprintf(f, "%s\n", all[i].lines[k]);
        kept++;
    }
    free_all(all, n);
    bool ok = fclose(f) == 0;
    // Written whole and then moved over the old one, so a crash mid-write cannot leave half a file.
#ifdef _WIN32
    ok = ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
#else
    ok = ok && rename(tmp, path) == 0;
#endif
    if (!ok) {
        picocalc_sim_log("cannot write %s", path);
        remove(tmp);
    }
    return ok;
}
