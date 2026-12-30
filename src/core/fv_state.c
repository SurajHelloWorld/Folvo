#include "folvo_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void ensure_dir(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0700);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0700);
}

static bool state_file_path(char *out, size_t out_sz) {
    const char *xdg = getenv("XDG_STATE_HOME");
    const char *home = getenv("HOME");
    char dir[1024];
    if (xdg && xdg[0]) {
        snprintf(dir, sizeof(dir), "%s/folvo", xdg);
    } else if (home && home[0]) {
        snprintf(dir, sizeof(dir), "%s/.local/state/folvo", home);
    } else {
        return false;
    }
    ensure_dir(dir);
    snprintf(out, out_sz, "%s/recent_positions.tsv", dir);
    return true;
}

static uint64_t fnv1a_path(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static void canonical_key(const char *pdf_path, char *out, size_t out_sz) {
    char *rp = realpath(pdf_path, NULL);
    const char *p = rp ? rp : pdf_path;
    snprintf(out, out_sz, "%016llx", (unsigned long long)fnv1a_path(p));
    free(rp);
}

bool fv_state_load(const char *pdf_path, int *out_page, float *out_zoom, int *out_rotation, bool *out_dark) {
    if (!pdf_path || !pdf_path[0]) return false;
    char sf[1100];
    if (!state_file_path(sf, sizeof(sf))) return false;
    FILE *f = fopen(sf, "r");
    if (!f) return false;

    char want[32];
    canonical_key(pdf_path, want, sizeof(want));

    char line[256];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        char key[32];
        int page = 0, rot = 0, dark = 0;
        float zoom = 1.0f;
        if (sscanf(line, "%31s\t%d\t%f\t%d\t%d", key, &page, &zoom, &rot, &dark) == 5) {
            if (strcmp(key, want) == 0) {
                if (out_page) *out_page = page;
                if (out_zoom) *out_zoom = zoom;
                if (out_rotation) *out_rotation = rot;
                if (out_dark) *out_dark = (dark != 0);
                found = true;
            }
        }
    }
    fclose(f);
    return found;
}

void fv_state_save(const char *pdf_path, int page, float zoom, int rotation, bool dark) {
    if (!pdf_path || !pdf_path[0]) return;
    char sf[1100];
    if (!state_file_path(sf, sizeof(sf))) return;

    char want[32];
    canonical_key(pdf_path, want, sizeof(want));

    /* Keep up to 256 recent entries, updating existing key in place. */
    char lines[256][128];
    int n = 0;
    FILE *f = fopen(sf, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f) && n < 255) {
            char key[32];
            if (sscanf(line, "%31s", key) == 1 && strcmp(key, want) == 0) {
                continue;
            }
            snprintf(lines[n], sizeof(lines[n]), "%s", line);
            size_t len = strlen(lines[n]);
            if (len > 0 && lines[n][len - 1] != '\n' && len + 1 < sizeof(lines[n])) {
                lines[n][len] = '\n';
                lines[n][len + 1] = '\0';
            }
            n++;
        }
        fclose(f);
    }

    char tmp[1120];
    snprintf(tmp, sizeof(tmp), "%s.tmp", sf);
    FILE *out = fopen(tmp, "w");
    if (!out) return;
    for (int i = (n > 250 ? n - 250 : 0); i < n; i++) {
        fputs(lines[i], out);
    }
    fprintf(out, "%s\t%d\t%.4f\t%d\t%d\n", want, page, zoom, rotation, dark ? 1 : 0);
    fclose(out);
    rename(tmp, sf);
}
