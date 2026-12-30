#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "warp.h"

/* ══════════════════════════════════════════════════════════════
 *  warp license <package>[@version]
 *
 *  The license of a package, before and after installation:
 *  - from the signed index: what the publisher states (an SPDX expression
 *    or a name) — known before a single byte is downloaded;
 *  - from an installed version: the full text in share/doc/<name>/LICENSE.
 *  Both are shown when both exist. The shipped text is the authority when
 *  they disagree, so it is printed first and in full.
 * ══════════════════════════════════════════════════════════════ */

static int print_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) fwrite(buf, 1, n, stdout);
    fclose(f);
    return 1;
}

int cmd_license(int argc, char **argv) {
    if (argc < 1) { warp_err("Usage: warp license <package>[@version]"); return 1; }

    char name[WARP_MAX_NAME] = "", want[WARP_MAX_NAME] = "";
    const char *at = strchr(argv[0], '@');
    if (at) {
        size_t nl = (size_t)(at - argv[0]);
        if (nl >= sizeof(name)) nl = sizeof(name) - 1;
        memcpy(name, argv[0], nl);
        snprintf(want, sizeof(want), "%s", at + 1);
    } else {
        snprintf(name, sizeof(name), "%s", argv[0]);
    }
    if (!store_name_ok(name)) { warp_err("Bad package name: %s", name); return 1; }

    int found = 0, text_shown = 0;

    /* 1. An installed version carries the text itself. */
    warp_version_t *v = NULL;
    int n = 0;
    if (store_versions(name, &v, &n) == WARP_OK && n > 0) {
        warp_version_t *pick = NULL;
        for (int i = 0; i < n; i++) {
            if (want[0] ? strcmp(v[i].version, want) == 0 : v[i].active) { pick = &v[i]; break; }
        }
        if (!pick && !want[0]) pick = &v[0];
        if (pick) {
            char path[600];
            snprintf(path, sizeof(path), "%s/files/share/doc/%s/LICENSE", pick->path, name);
            printf("\n  " WARP_BOLD "%s" WARP_RESET " %s  (%s)\n\n", name, pick->version, path);
            if (print_file(path)) { found = 1; text_shown = 1; }
            else printf("  this version ships no share/doc/%s/LICENSE\n", name);
        }
    }
    free(v);

    /* 2. The signed index states the license before anything is downloaded. */
    warp_index_t idx;
    if (index_load(&idx, 0) == WARP_OK) {
        int header = 0;
        for (int i = 0; i < idx.count; i++) {
            const warp_pkg_entry_t *e = &idx.entries[i];
            if (strcmp(e->name, name) != 0 || !e->license[0]) continue;
            if (want[0] && strcmp(e->version, want) != 0) continue;
            if (!header) {
                if (!text_shown) printf("\n  " WARP_BOLD "%s" WARP_RESET "\n\n", name);
                printf("  License (from the index):\n");
                header = 1;
            }
            printf("    %-14s [%s]  %s%s\n", e->version, e->repo, e->license, e->versioned ? "" : "  (latest)");
            found = 1;
        }
        index_free(&idx);
    }

    if (text_shown) printf("\n");
    if (!found) {
        if (want[0]) warp_err("%s: version %s is neither installed nor in the index", name, want);
        else warp_err("%s: not installed, and the index states no license "
                      "(the text is in share/doc/%s/LICENSE after installation)", name, name);
        return 1;
    }
    return 0;
}
