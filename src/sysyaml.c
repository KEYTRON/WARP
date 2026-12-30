/*
 * sysyaml.c - the declarative system manifest: `warp export` and `warp apply`.
 *
 * system.yaml is a small, hand-written subset of YAML: a schema number and a
 * list of packages, each with a name, an optional version, an optional pin
 * and optional components. Everything is parsed here by hand (no YAML
 * library), every error names the file and the line. The commands call
 * cmd_install / cmd_switch / cmd_pin / cmd_unpin / cmd_remove in-process, so
 * --root, --platform and the store of this process are kept.
 */
#include "warp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>

#define SY_MAX_COMPONENTS WARP_MAX_COMPONENTS
#define SY_MAX_ARGS       (2 + 2 * SY_MAX_COMPONENTS + 1)

typedef struct {
    char name[WARP_MAX_NAME];
    char version[WARP_MAX_NAME];
    int  has_version;
    int  pin;                                   /* -1 not stated, 0 false, 1 true */
    char with[SY_MAX_COMPONENTS][WARP_MAX_NAME];
    int  with_count;
    char without[SY_MAX_COMPONENTS][WARP_MAX_NAME];
    int  without_count;
    int  line;
} sy_pkg_t;

typedef struct {
    sy_pkg_t *items;
    int       count, cap;
} sy_manifest_t;

static void sy_free(sy_manifest_t *m) {
    free(m->items);
    m->items = NULL;
    m->count = m->cap = 0;
}

static sy_pkg_t *sy_push(sy_manifest_t *m) {
    if (m->count >= m->cap) {
        int cap = m->cap ? m->cap * 2 : 16;
        sy_pkg_t *n = realloc(m->items, (size_t)cap * sizeof(*n));
        if (!n) return NULL;
        m->items = n;
        m->cap = cap;
    }
    sy_pkg_t *p = &m->items[m->count++];
    memset(p, 0, sizeof(*p));
    p->pin = -1;
    return p;
}

/* ── small text helpers ──────────────────────────────────────── */

static char *sy_trim(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = '\0';
    return s;
}

/* A comment starts at an unquoted '#'. */
static void sy_strip_comment(char *s) {
    char q = 0;
    for (char *p = s; *p; p++) {
        if (q) { if (*p == q) q = 0; continue; }
        if (*p == '"' || *p == '\'') { q = *p; continue; }
        if (*p == '#') { *p = '\0'; return; }
    }
}

static void sy_unquote(char *s) {
    size_t n = strlen(s);
    if (n >= 2 && ((s[0] == '"' && s[n - 1] == '"') || (s[0] == '\'' && s[n - 1] == '\''))) {
        memmove(s, s + 1, n - 2);
        s[n - 2] = '\0';
    }
}

static int sy_parse_bool(const char *v, int *out) {
    if (!strcmp(v, "true") || !strcmp(v, "yes") || !strcmp(v, "on") || !strcmp(v, "1")) { *out = 1; return 1; }
    if (!strcmp(v, "false") || !strcmp(v, "no") || !strcmp(v, "off") || !strcmp(v, "0")) { *out = 0; return 1; }
    return 0;
}

static int sy_list_add(char (*dst)[WARP_MAX_NAME], int *count, const char *v) {
    if (!*v) return 0;
    if (*count >= SY_MAX_COMPONENTS) return -1;
    if (!store_name_ok(v)) return -1;
    snprintf(dst[(*count)++], WARP_MAX_NAME, "%s", v);
    return 0;
}

/* "[a, b]" (or a bare "a") -> the component names. */
static int sy_parse_list(char *val, char (*dst)[WARP_MAX_NAME], int *count) {
    char *s = sy_trim(val);
    size_t n = strlen(s);
    if (n >= 2 && s[0] == '[' && s[n - 1] == ']') {
        s[n - 1] = '\0';
        s = sy_trim(s + 1);
        if (!*s) return 0;
        char *tok = s;
        for (char *p = s; ; p++) {
            if (*p == ',' || *p == '\0') {
                char save = *p;
                *p = '\0';
                char *item = sy_trim(tok);
                sy_unquote(item);
                if (sy_list_add(dst, count, item) != 0) return -1;
                if (!save) break;
                tok = p + 1;
            }
        }
        return 0;
    }
    sy_unquote(s);
    return sy_list_add(dst, count, s);
}

/* ── parsing ─────────────────────────────────────────────────── */

static int sy_item_key(sy_pkg_t *p, char *key, char *val, int line, const char *file) {
    if (!strcmp(key, "name")) {
        sy_unquote(val);
        if (!*val) { warp_err("%s:%d: empty package name", file, line); return -1; }
        if (!store_name_ok(val)) { warp_err("%s:%d: bad package name '%s'", file, line, val); return -1; }
        snprintf(p->name, sizeof(p->name), "%s", val);
        return 0;
    }
    if (!strcmp(key, "version")) {
        sy_unquote(val);
        if (!*val) { warp_err("%s:%d: 'version' needs a value", file, line); return -1; }
        p->has_version = 1;
        snprintf(p->version, sizeof(p->version), "%s", val);
        return 0;
    }
    if (!strcmp(key, "pin")) {
        int b;
        sy_unquote(val);
        if (!sy_parse_bool(val, &b)) {
            warp_err("%s:%d: 'pin' must be true or false, not '%s'", file, line, val);
            return -1;
        }
        p->pin = b;
        return 0;
    }
    if (!strcmp(key, "with") || !strcmp(key, "without")) {
        int is_with = !strcmp(key, "with");
        if (sy_parse_list(val, is_with ? p->with : p->without, is_with ? &p->with_count : &p->without_count) != 0) {
            warp_err("%s:%d: bad or too many components in '%s'", file, line, key);
            return -1;
        }
        return 0;
    }
    warp_err("%s:%d: unknown key '%s' in a package (name, version, pin, with, without)", file, line, key);
    return -1;
}

/* Reads and validates a manifest; 0 on success, -1 (with a message) otherwise. */
static int sy_parse(const char *file, sy_manifest_t *m) {
    size_t len = 0;
    char *text = read_file(file, &len);
    if (!text) { warp_err("Cannot read %s", file); return -1; }

    int in_packages = 0, have_packages = 0, rc = 0, line = 0;
    sy_pkg_t *cur = NULL;
    char *p = text;
    while (*p && rc == 0) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *s = p;
        p = nl ? nl + 1 : s + strlen(s);
        line++;
        sy_strip_comment(s);
        s = sy_trim(s);
        if (!*s) continue;

        if (!in_packages) {
            if (s[0] == '-') {
                warp_err("%s:%d: a package item before the 'packages:' section", file, line);
                rc = -1;
                break;
            }
            char *colon = strchr(s, ':');
            if (!colon) {
                warp_err("%s:%d: expected 'key: value' or 'key:', got '%s'", file, line, s);
                rc = -1;
                break;
            }
            *colon = '\0';
            char *key = sy_trim(s), *val = sy_trim(colon + 1);
            if (!strcmp(key, "schema")) {
                char *end;
                sy_unquote(val);
                long v = *val ? strtol(val, &end, 10) : 0;
                if (!*val || *end || v != 1) {
                    warp_err("%s:%d: unsupported schema '%s' (this warp reads schema: 1)", file, line, val);
                    rc = -1;
                    break;
                }
                continue;
            }
            if (!strcmp(key, "packages")) {
                if (*val) {
                    warp_err("%s:%d: 'packages:' takes no value; list the items with '-' below it", file, line);
                    rc = -1;
                    break;
                }
                in_packages = have_packages = 1;
                continue;
            }
            warp_err("%s:%d: unknown key '%s' (schema, packages)", file, line, key);
            rc = -1;
            break;
        }

        if (s[0] == '-') {
            char *rest = sy_trim(s + 1);
            cur = sy_push(m);
            if (!cur) { warp_err("Out of memory"); rc = -1; break; }
            cur->line = line;
            if (!*rest) continue;                /* "- name: x" on the following lines */
            char *colon = strchr(rest, ':');
            if (colon) {
                *colon = '\0';
                if (sy_item_key(cur, sy_trim(rest), sy_trim(colon + 1), line, file) != 0) { rc = -1; break; }
                continue;
            }
            /* shorthand: - alpha  /  - alpha@1.0.0 */
            sy_unquote(rest);
            char *at = strchr(rest, '@');
            if (at) {
                *at = '\0';
                if (!at[1]) {
                    warp_err("%s:%d: '%s@' needs a version", file, line, rest);
                    rc = -1;
                    break;
                }
                cur->has_version = 1;
                snprintf(cur->version, sizeof(cur->version), "%s", at + 1);
            }
            if (!*rest) { warp_err("%s:%d: empty package name", file, line); rc = -1; break; }
            if (!store_name_ok(rest)) { warp_err("%s:%d: bad package name '%s'", file, line, rest); rc = -1; break; }
            snprintf(cur->name, sizeof(cur->name), "%s", rest);
            continue;
        }

        char *colon = strchr(s, ':');
        if (!colon) {
            warp_err("%s:%d: expected '- item' or 'key: value', got '%s'", file, line, s);
            rc = -1;
            break;
        }
        if (!cur) {
            warp_err("%s:%d: '%s' comes before the first '- ' package item", file, line, s);
            rc = -1;
            break;
        }
        *colon = '\0';
        if (sy_item_key(cur, sy_trim(s), sy_trim(colon + 1), line, file) != 0) { rc = -1; break; }
    }
    free(text);

    if (rc == 0 && !have_packages) {
        warp_err("%s: no 'packages:' section", file);
        rc = -1;
    }
    for (int i = 0; rc == 0 && i < m->count; i++)
        if (!m->items[i].name[0]) {
            warp_err("%s:%d: a package item without a name", file, m->items[i].line);
            rc = -1;
        }
    return rc;
}

/* ── export ──────────────────────────────────────────────────── */

static int sy_cmp(const void *a, const void *b) {
    return strcmp(((const sy_pkg_t *)a)->name, ((const sy_pkg_t *)b)->name);
}

/* The components this stored version was installed with: a part that is not
 * unpacked although it would be by default goes to `without`, a part that is
 * unpacked although it would not be by default goes to `with`. */
static void sy_components_of(const char *store_pkg, sy_pkg_t *p) {
    char mpath[768];
    snprintf(mpath, sizeof(mpath), "%s/manifest.json", store_pkg);
    size_t len = 0;
    char *text = read_file(mpath, &len);
    if (!text) return;
    json_t *jm = json_parse(text);
    free(text);
    if (!jm) return;
    json_t *jc = json_get(jm, "components");
    if (!jc || jc->type != JSON_ARRAY) { json_free(jm); return; }

    char disabled[256] = "";
    store_components_disabled(store_pkg, disabled, sizeof(disabled));
    for (int i = 0; i < jc->v.arr.count; i++) {
        json_t *c = jc->v.arr.items[i];
        if (!c || c->type != JSON_OBJECT) continue;
        const char *cn = json_str(c, "name", "");
        if (!*cn) continue;
        int def = 1;
        json_t *jd = json_get(c, "default");
        if (jd && jd->type == JSON_BOOL) def = jd->v.b;
        int off = 0;
        char names[256];
        snprintf(names, sizeof(names), "%s", disabled);
        for (char *tok = strtok(names, " "); tok; tok = strtok(NULL, " "))
            if (!strcmp(tok, cn)) off = 1;
        if (off) {
            if (p->without_count < SY_MAX_COMPONENTS)
                snprintf(p->without[p->without_count++], WARP_MAX_NAME, "%s", cn);
        } else if (!def) {
            if (p->with_count < SY_MAX_COMPONENTS)
                snprintf(p->with[p->with_count++], WARP_MAX_NAME, "%s", cn);
        }
    }
    json_free(jm);
}

static void sy_write_list(FILE *f, const char *key, char (*items)[WARP_MAX_NAME], int count) {
    if (!count) return;
    fprintf(f, "    %s: [", key);
    for (int i = 0; i < count; i++) fprintf(f, "%s%s", i ? ", " : "", items[i]);
    fprintf(f, "]\n");
}

static void sy_write(FILE *f, const sy_pkg_t *items, int count) {
    fprintf(f, "# WARP declarative system manifest\n");
    fprintf(f, "schema: 1\n");
    fprintf(f, "packages:\n");
    for (int i = 0; i < count; i++) {
        const sy_pkg_t *p = &items[i];
        fprintf(f, "  - name: %s\n", p->name);
        if (p->has_version) fprintf(f, "    version: %s\n", p->version);
        fprintf(f, "    pin: %s\n", p->pin == 1 ? "true" : "false");
        sy_write_list(f, "with", (char (*)[WARP_MAX_NAME])p->with, p->with_count);
        sy_write_list(f, "without", (char (*)[WARP_MAX_NAME])p->without, p->without_count);
    }
}

int cmd_export(int argc, char **argv) {
    const char *path = NULL;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1]) { warp_err("Unknown option: %s", a); return 1; }
        if (path) { warp_err("Usage: warp export [path]"); return 1; }
        path = a;
    }

    store_init();
    warp_installed_t *list = NULL;
    int count = 0;
    if (store_list(&list, &count) != WARP_OK) { warp_err("Cannot read the store"); return 1; }

    sy_pkg_t *items = count > 0 ? calloc((size_t)count, sizeof(*items)) : NULL;
    if (count > 0 && !items) { store_free_list(list, count); warp_err("Out of memory"); return 1; }
    for (int i = 0; i < count; i++) {
        sy_pkg_t *p = &items[i];
        snprintf(p->name, sizeof(p->name), "%s", list[i].name);
        snprintf(p->version, sizeof(p->version), "%s", list[i].version);
        p->has_version = list[i].version[0] && strcmp(list[i].version, "?") != 0;
        p->pin = store_pin_get(list[i].name, NULL, 0) ? 1 : 0;
        sy_components_of(list[i].store_path, p);
    }
    if (count > 1) qsort(items, (size_t)count, sizeof(*items), sy_cmp);

    FILE *f = stdout;
    char tmp[600];
    if (path && strcmp(path, "-") != 0) {
        snprintf(tmp, sizeof(tmp), "%s.tmp%ld", path, (long)getpid());
        f = fopen(tmp, "w");
        if (!f) {
            warp_err("Cannot write %s", tmp);
            free(items);
            store_free_list(list, count);
            return 1;
        }
    }
    sy_write(f, items, count);

    int rc = 0;
    if (f != stdout) {
        if (fflush(f) != 0 || fclose(f) != 0 || rename(tmp, path) != 0) {
            warp_err("Cannot write %s", path);
            unlink(tmp);
            rc = 1;
        } else {
            warp_ok("Wrote %s (%d package%s)", path, count, count == 1 ? "" : "s");
        }
    }
    free(items);
    store_free_list(list, count);
    return rc;
}

/* ── apply ───────────────────────────────────────────────────── */

static int sy_in_store(const char *name, const char *version) {
    warp_version_t *v = NULL;
    int n = 0, found = 0;
    if (store_versions(name, &v, &n) == WARP_OK)
        for (int i = 0; i < n; i++)
            if (!strcmp(v[i].version, version)) found = 1;
    free(v);
    return found;
}

static int sy_install(sy_pkg_t *p, const char *spec) {
    char *av[SY_MAX_ARGS];
    int an = 0;
    av[an++] = (char *)spec;
    for (int i = 0; i < p->with_count && an + 2 < SY_MAX_ARGS; i++) { av[an++] = "--with"; av[an++] = p->with[i]; }
    for (int i = 0; i < p->without_count && an + 2 < SY_MAX_ARGS; i++) { av[an++] = "--without"; av[an++] = p->without[i]; }
    av[an] = NULL;
    return cmd_install(an, av);
}

static int sy_pin(const char *name) {
    char *av[2];
    av[0] = (char *)name;
    av[1] = NULL;
    return cmd_pin(1, av);
}

static int sy_unpin(const char *name) {
    char *av[2];
    av[0] = (char *)name;
    av[1] = NULL;
    return cmd_unpin(1, av);
}

int cmd_apply(int argc, char **argv) {
    const char *path = NULL;
    int dry = 0, prune = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--dry-run")) dry = 1;
        else if (!strcmp(a, "--prune")) prune = 1;
        else if (a[0] == '-' && a[1]) { warp_err("Unknown option: %s", a); return 1; }
        else if (!path) path = a;
        else { warp_err("Usage: warp apply [path] [--dry-run] [--prune]"); return 1; }
    }
    if (!path) path = path_exists("system.yaml") ? "system.yaml" : "/etc/warp/system.yaml";

    sy_manifest_t man;
    memset(&man, 0, sizeof(man));
    if (sy_parse(path, &man) != 0) { sy_free(&man); return 1; }

    store_init();
    warp_installed_t *list = NULL;
    int count = 0;
    if (store_list(&list, &count) != WARP_OK) {
        warp_err("Cannot read the store");
        sy_free(&man);
        return 1;
    }

    int n_install = 0, n_switch = 0, n_same = 0, n_prune = 0, failed = 0;

    for (int i = 0; i < man.count; i++) {
        sy_pkg_t *p = &man.items[i];
        const warp_installed_t *inst = NULL;
        for (int j = 0; j < count; j++)
            if (!strcmp(list[j].name, p->name)) { inst = &list[j]; break; }

        char spec[WARP_MAX_NAME * 2 + 2];
        if (p->has_version) snprintf(spec, sizeof(spec), "%s@%s", p->name, p->version);
        else snprintf(spec, sizeof(spec), "%s", p->name);

        if (!inst) {
            if (dry) printf("+ install %s\n", spec);
            else if (sy_install(p, spec) != 0) {
                warp_err("apply: cannot install %s", spec);
                failed++;
                continue;
            } else n_install++;
        } else if (!p->has_version || !strcmp(inst->version, p->version)) {
            n_same++;
            if (dry) printf("= ok %s%s%s\n", p->name, p->has_version ? " " : "", p->has_version ? p->version : "");
        } else if (sy_in_store(p->name, p->version) && !p->with_count && !p->without_count) {
            if (dry) printf("~ switch %s %s\n", p->name, p->version);
            else {
                char *av[3];
                av[0] = p->name; av[1] = p->version; av[2] = NULL;
                if (cmd_switch(2, av) != 0) {
                    warp_err("apply: cannot switch %s to %s", p->name, p->version);
                    failed++;
                    continue;
                }
                n_switch++;
            }
        } else {
            if (dry) printf("+ install %s\n", spec);
            else if (sy_install(p, spec) != 0) {
                warp_err("apply: cannot install %s", spec);
                failed++;
                continue;
            } else n_install++;
        }

        /* Pin sync: after the version is the wanted one. */
        int pinned = store_pin_get(p->name, NULL, 0) != 0;
        if (p->pin == 1 && !pinned) {
            if (dry) printf("* pin %s\n", p->name);
            else if (sy_pin(p->name) != 0) failed++;
        } else if (p->pin == 0 && pinned) {
            if (dry) printf("* unpin %s\n", p->name);
            else if (sy_unpin(p->name) != 0) failed++;
        }
    }

    if (prune) {
        for (int j = 0; j < count; j++) {
            int declared = 0;
            for (int i = 0; i < man.count; i++)
                if (!strcmp(man.items[i].name, list[j].name)) { declared = 1; break; }
            if (declared) continue;
            if (dry) { printf("- prune %s\n", list[j].name); n_prune++; continue; }
            if (store_pin_get(list[j].name, NULL, 0)) sy_unpin(list[j].name);
            char *av[3];
            av[0] = list[j].name; av[1] = (char *)"--force"; av[2] = NULL;
            if (cmd_remove(2, av) != 0) failed++;
            else n_prune++;
        }
    }

    printf("applied: %d installed, %d switched, %d unchanged, %d pruned\n",
           n_install, n_switch, n_same, n_prune);

    store_free_list(list, count);
    sy_free(&man);
    return failed ? 1 : 0;
}
