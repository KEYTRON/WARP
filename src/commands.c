#include <stdio.h>
#include <signal.h>
#include <strings.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdarg.h>
#include "warp.h"

/* ── shared install machinery ────────────────────────────────── */

/* Fetch the archive for `entry` into `tmp_path`: P2P first, then the
 * published URL and the repository's mirrors. Returns WARP_OK only if the
 * bytes hash to entry->sha256. */
static int fetch_archive(const warp_pkg_entry_t *entry, const warp_repo_t *repo,
                         const char *peer_list_url, const char *tmp_path) {
    /* WARP_NO_P2P: a build against its own repository. WARP_PEERS names the
     * peers itself, so it works for a repository with no tracker as well. */
    if (!getenv("WARP_NO_P2P") && ((peer_list_url && peer_list_url[0]) || getenv("WARP_PEERS"))) {
        warp_peer_list_t peers;
        if (p2p_load_peers(&peers, peer_list_url) == WARP_OK && peers.count > 0) {
            warp_info("Found %d peer(s) — trying P2P download...", peers.count);
            if (p2p_download(entry->name, entry->sha256, tmp_path, &peers) == WARP_OK)
                return WARP_OK;   /* SHA256 already verified inside p2p_download */
            warp_warn("P2P failed — falling back to direct download");
        } else {
            warp_warn("No peers available — downloading directly");
        }
    }

    warp_dl_opts_t dl = { .show_progress = 1 };
    if (warp_download_pkg(entry->url, repo, tmp_path, &dl) != WARP_OK) {
        warp_err("Download failed");
        return WARP_ERR_NET;
    }
    warp_info("Verifying integrity...");
    if (strcmp(dl.computed_sha256, entry->sha256) != 0) {
        warp_err("SHA256 mismatch!");
        warp_err("  Expected: %s", entry->sha256);
        warp_err("  Got:      %s", dl.computed_sha256);
        remove(tmp_path);
        return WARP_ERR_HASH;
    }
    return WARP_OK;
}

/* Rebuild the new archive from an installed version plus a published delta.
 * Returns WARP_OK with the archive at tmp_path (sha256 == entry->sha256),
 * or an error so the caller can fall back to a full download. */
static int fetch_via_delta(const warp_pkg_entry_t *entry, const warp_repo_t *repo,
                           const warp_installed_t *installed, const char *tmp_path) {
    char sha_path[600], old_archive[600];
    snprintf(sha_path,    sizeof(sha_path),    "%s/sha256",       installed->store_path);
    snprintf(old_archive, sizeof(old_archive), "%s/package.warp", installed->store_path);
    size_t n = 0;
    char *old_sha = read_file(sha_path, &n);
    if (!old_sha || !path_exists(old_archive)) { free(old_sha); return WARP_ERR_NOENT; }
    old_sha[strcspn(old_sha, "\r\n")] = '\0';

    const warp_delta_ref_t *ref = NULL;
    for (int i = 0; i < entry->delta_count; i++)
        if (strcmp(entry->deltas[i].from_sha256, old_sha) == 0) { ref = &entry->deltas[i]; break; }
    free(old_sha);
    if (!ref) return WARP_ERR_NOENT;

    printf("  Delta available: %.1f KB instead of %.1f KB (%.0f%% less)\n",
           (double)ref->size / 1024.0, (double)entry->size / 1024.0,
           entry->size ? 100.0 * (1.0 - (double)ref->size / (double)entry->size) : 0.0);

    char delta_tmp[600];
    snprintf(delta_tmp, sizeof(delta_tmp), "%s.delta", tmp_path);
    warp_dl_opts_t dl = { .show_progress = 1 };
    if (warp_download_pkg(ref->url, repo, delta_tmp, &dl) != WARP_OK) {
        warp_warn("Delta download failed");
        return WARP_ERR_NET;
    }
    if (strcmp(dl.computed_sha256, ref->sha256) != 0) {
        warp_warn("Delta SHA256 mismatch — ignoring it");
        remove(delta_tmp);
        return WARP_ERR_HASH;
    }

    char out_sha[WARP_SHA256_HEX];
    int rc = delta_apply(old_archive, delta_tmp, tmp_path, entry->sha256, out_sha);
    remove(delta_tmp);
    if (rc != WARP_OK) return rc;
    if (strcmp(out_sha, entry->sha256) != 0) {
        warp_warn("Rebuilt archive does not match the index — falling back to full download");
        remove(tmp_path);
        return WARP_ERR_HASH;
    }
    warp_ok("Archive rebuilt from delta, SHA256 verified");
    return WARP_OK;
}

/* Extract the manifest, add the (already verified) archive to the store
 * and activate it. */
/* Component choice across the two steps of an install: what the version being
 * replaced left out (install_entry fills it before install_archive runs) and
 * what install_archive left out in the end (install_entry reports it). */
static char g_prev_disabled[256];
static char g_last_disabled[256];

static int install_archive(const warp_pkg_entry_t *entry, const char *tmp_path) {
    char manifest_tmp[600];
    snprintf(manifest_tmp, sizeof(manifest_tmp), WARP_TMP_DIR "/warp-%s-manifest.json", entry->name);
    char cmd[1400];
    int is_zstd = warp_is_zstd(tmp_path);
    if (is_zstd == -1) { warp_err("Cannot read archive"); return WARP_ERR_IO; }
    if (is_zstd == 1) {
        if (system("command -v zstd >/dev/null 2>&1") != 0) {
            warp_err("zstd archive but 'zstd' command not found in PATH");
            return WARP_ERR_IO;
        }
        snprintf(cmd, sizeof(cmd), "zstd -dc '%s' | tar -xf - -O manifest.json > '%s' 2>/dev/null",
                 tmp_path, manifest_tmp);
    } else {
        snprintf(cmd, sizeof(cmd), "tar -xzf '%s' -O manifest.json > '%s' 2>/dev/null",
                 tmp_path, manifest_tmp);
    }
    system(cmd);

    warp_manifest_t manifest;
    memset(&manifest, 0, sizeof(manifest));
    strncpy(manifest.name,    entry->name,    WARP_MAX_NAME-1);
    strncpy(manifest.version, entry->version, WARP_MAX_NAME-1);

    size_t mlen;
    char *ms = read_file(manifest_tmp, &mlen);
    if (ms) {
        json_t *jm = json_parse(ms);
        free(ms);
        if (jm) {
            /* The signed index is authoritative; a manifest that claims to be
             * something else means the archive is not what the index promised
             * (or the publisher mislabelled it) — either way, refuse. */
            json_t *jn = json_get(jm, "name");
            json_t *jv = json_get(jm, "version");
            if ((jn && jn->type == JSON_STRING && strcmp(jn->v.s, entry->name) != 0) ||
                (jv && jv->type == JSON_STRING && strcmp(jv->v.s, entry->version) != 0)) {
                warp_err("Archive manifest says %s %s, index says %s %s — refusing",
                         jn && jn->type == JSON_STRING ? jn->v.s : "?",
                         jv && jv->type == JSON_STRING ? jv->v.s : "?",
                         entry->name, entry->version);
                json_free(jm);
                remove(tmp_path);
                return WARP_ERR_SIG;
            }
            json_t *jd = json_get(jm, "deps");
            if (jd && jd->type == JSON_ARRAY) {
                for (int i = 0; i < jd->v.arr.count; i++) {
                    json_t *d = jd->v.arr.items[i];
                    const char *dn = !d ? NULL : d->type == JSON_STRING ? d->v.s
                                   : d->type == JSON_OBJECT ? json_str(d, "name", NULL) : NULL;
                    if (!dn) continue;
                    char dep[WARP_MAX_NAME];
                    strncpy(dep, dn, sizeof(dep) - 1);
                    dep[sizeof(dep) - 1] = '\0';
                    dep[strcspn(dep, "@=<>~ ")] = '\0';        /* drop any version qualifier */
                    int known = 0;
                    for (int k = 0; k < entry->dep_count && !known; k++)
                        known = strcmp(entry->deps[k].name, dep) == 0;
                    if (!known) {
                        warp_err("Archive manifest depends on '%s' but the index does not list it — refusing", dep);
                        json_free(jm);
                        remove(tmp_path);
                        return WARP_ERR_SIG;
                    }
                }
            }
            json_t *bins = json_get(jm, "install_bins");
            if (bins && bins->type == JSON_ARRAY) {
                for (int i = 0; i < bins->v.arr.count && i < WARP_MAX_BINS; i++) {
                    json_t *b = bins->v.arr.items[i];
                    if (b && b->type == JSON_STRING)
                        strncpy(manifest.install_bins[manifest.bins_count++], b->v.s, WARP_MAX_NAME-1);
                }
            }
            /* Optional components: only plain path prefixes are taken, so they
             * can go into the tar command as they are. */
            manifest.comp_count = 0;
            json_t *jc = json_get(jm, "components");
            if (jc && jc->type == JSON_ARRAY) {
                for (int i = 0; i < jc->v.arr.count && manifest.comp_count < WARP_MAX_COMPONENTS; i++) {
                    json_t *c = jc->v.arr.items[i];
                    if (!c || c->type != JSON_OBJECT) continue;
                    const char *cn = json_str(c, "name", "");
                    if (!*cn || !store_name_ok(cn)) continue;
                    warp_component_t *comp = &manifest.components[manifest.comp_count];
                    memset(comp, 0, sizeof(*comp));
                    strncpy(comp->name, cn, sizeof(comp->name) - 1);
                    json_t *jp = json_get(c, "paths");
                    if (jp && jp->type == JSON_ARRAY) {
                        for (int k = 0; k < jp->v.arr.count; k++) {
                            json_t *p = jp->v.arr.items[k];
                            if (!p || p->type != JSON_STRING || !*p->v.s) continue;
                            if (strspn(p->v.s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._/+-") != strlen(p->v.s)) continue;
                            if (strstr(p->v.s, "..")) continue;
                            size_t used = strlen(comp->paths);
                            snprintf(comp->paths + used, sizeof(comp->paths) - used, "%s%s", used ? " " : "", p->v.s);
                        }
                    }
                    comp->def = 1;
                    json_t *jdf = json_get(c, "default");
                    if (jdf && jdf->type == JSON_BOOL) comp->def = jdf->v.b;
                    manifest.comp_count++;
                }
            }
            json_free(jm);
        }
    }
    remove(manifest_tmp);

    char hash12[13];
    strncpy(hash12, entry->sha256, 12);
    hash12[12] = '\0';

    warp_info("Installing to store...");
    /* Which components to unpack: the defaults, then what the version being
     * replaced left out (an upgrade keeps the choice), then --with/--without. */
    char disabled[256] = "";
    if (manifest.comp_count > 0) {
        int want[WARP_MAX_COMPONENTS];
        char names[256] = "";
        for (int i = 0; i < manifest.comp_count; i++) {
            want[i] = manifest.components[i].def;
            if (names[0]) strncat(names, ", ", sizeof(names) - strlen(names) - 1);
            strncat(names, manifest.components[i].name, sizeof(names) - strlen(names) - 1);
        }
        if (!*g_install_with && !*g_install_without && g_prev_disabled[0]) {
            for (char *tok = strtok(g_prev_disabled, " "); tok; tok = strtok(NULL, " "))
                for (int i = 0; i < manifest.comp_count; i++)
                    if (strcmp(manifest.components[i].name, tok) == 0) want[i] = 0;
        }
        for (int pass = 0; pass < 2; pass++) {
            const char *list = pass ? g_install_without : g_install_with;
            char work[256];
            snprintf(work, sizeof(work), "%s", list);
            for (char *tok = strtok(work, " "); tok; tok = strtok(NULL, " ")) {
                int found = 0;
                for (int i = 0; i < manifest.comp_count; i++)
                    if (strcmp(manifest.components[i].name, tok) == 0) { want[i] = pass ? 0 : 1; found = 1; }
                if (!found) {
                    warp_err("%s has no component '%s' (it has: %s)", entry->name, tok, names);
                    remove(tmp_path);
                    return WARP_ERR_INVAL;
                }
            }
        }
        for (int i = 0; i < manifest.comp_count; i++)
            if (!want[i]) {
                if (disabled[0]) strncat(disabled, " ", sizeof(disabled) - strlen(disabled) - 1);
                strncat(disabled, manifest.components[i].name, sizeof(disabled) - strlen(disabled) - 1);
            }
    }
    snprintf(g_last_disabled, sizeof(g_last_disabled), "%s", disabled);
    if (store_add_ex(&manifest, tmp_path, entry->sha256, disabled) != WARP_OK) {
        warp_err("Failed to add to store");
        remove(tmp_path);
        return WARP_ERR_IO;
    }
    remove(tmp_path);
    store_write_deps(entry->name, hash12, entry);

    if (store_activate(entry->name, hash12) != WARP_OK) {
        warp_err("Failed to activate package");
        return WARP_ERR_IO;
    }
    return WARP_OK;
}

/* A repository's own tracker, from its signed index. Only the built-in k1os
 * repository falls back to the compiled-in tracker: a third-party repository
 * without a tracker gets no P2P, and its installs are never reported to ours. */
static const char *repo_tracker(const warp_repo_t *repo) {
    if (repo->peer_list_url[0]) return repo->peer_list_url;
    return repo->builtin ? WARP_TRACKER_URL "/peers" : "";
}

static void announce(const warp_pkg_entry_t *entry, const warp_repo_t *repo) {
    /* WARP_NO_P2P: offline runs and the test suite never talk to the tracker. */
    if (getenv("WARP_NO_P2P")) return;
    if (g_warp_root[0] || !warp_target_is_host()) return;   /* a staged system is not a seeding node */
    const char *tracker = repo_tracker(repo);
    if (!tracker[0]) return;
    /* Tracker announce base should not include dashboard or peer-list paths. */
    char announce_url[WARP_MAX_URL];
    snprintf(announce_url, sizeof(announce_url), "%s", tracker);
    char *tail = strstr(announce_url, "/dashboard");
    if (tail) *tail = '\0';
    tail = strstr(announce_url, "/peers");
    if (tail) *tail = '\0';
    if (p2p_announce(announce_url, entry->name, entry->sha256, node_port(), 0) == WARP_OK)
        warp_info("Announced to tracker — now seeding %s", entry->name);
}

static void print_entry_header(const warp_pkg_entry_t *entry) {
    printf("\n  " WARP_BOLD "%s" WARP_RESET " %s  [%s]\n", entry->name, entry->version, entry->repo);
    if (entry->description[0]) printf("  %s\n", entry->description);
    if (entry->size > 0) printf("  Size: %.1f KB\n\n", (double)entry->size / 1024.0);
}

static int install_entry(const warp_index_t *idx, const warp_pkg_entry_t *entry,
                         const warp_installed_t *installed);

/* ── dependencies ────────────────────────────────────────────────
 * The signed index pins each dependency by name and exact version, in the
 * same repository unless it names another one. Before a package is installed
 * its dependencies are: left alone when that version is already active;
 * installed when missing; moved to the wanted version when another one is
 * active and not pinned (a pin is a deliberate choice: warn, keep it). In a
 * cycle the package already being installed up the chain counts as there; a
 * chain deeper than DEP_DEPTH stops with an error. */
#define DEP_DEPTH 24
static char dep_chain[DEP_DEPTH][WARP_MAX_NAME];
static int  dep_depth;

static int install_deps(const warp_index_t *idx, const warp_pkg_entry_t *entry) {
    for (int i = 0; i < entry->dep_count; i++) {
        const warp_dep_ref_t *d = &entry->deps[i];
        if (!store_name_ok(d->name)) { warp_err("%s: bad dependency name '%s'", entry->name, d->name); return WARP_ERR_INVAL; }
        int in_chain = 0;
        for (int k = 0; k < dep_depth; k++) in_chain |= strcmp(dep_chain[k], d->name) == 0;
        if (in_chain) {
            /* A desktop's parts need each other at run time: the package up the chain
             * is being installed right now and satisfies this one. */
            warp_info("%s needs %s, which is being installed already (cycle)", entry->name, d->name);
            continue;
        }

        warp_installed_t inst;
        memset(&inst, 0, sizeof(inst));
        int have = store_is_installed(d->name, &inst);
        if (have) {
            warp_version_t *v; int n;
            store_versions(d->name, &v, &n);
            for (int k = 0; k < n; k++) if (v[k].active) snprintf(inst.version, sizeof(inst.version), "%s", v[k].version);
            free(v);
            if (!d->version[0] || strcmp(inst.version, d->version) == 0) continue;
            char pin[WARP_MAX_NAME];
            if (store_pin_get(d->name, pin, sizeof(pin))) {
                warp_warn("%s wants %s %s, but %s is pinned at %s: left alone", entry->name, d->name, d->version, d->name, pin);
                continue;
            }
        }

        char spec[WARP_REPO_NAME + 2 * WARP_MAX_NAME + 4];
        snprintf(spec, sizeof(spec), "%s/%s%s%s", d->repo[0] ? d->repo : entry->repo, d->name,
                 d->version[0] ? "@" : "", d->version);
        warp_pkg_entry_t dep;
        if (index_find(idx, spec, &dep) != WARP_OK) {
            warp_err("%s needs %s, which repository %s does not publish", entry->name, spec,
                     d->repo[0] ? d->repo : entry->repo);
            return WARP_ERR_NOENT;
        }
        if (have) {
            /* Moving it would break whoever needs the version that is active now. */
            char what[3 * WARP_MAX_NAME + 64];
            snprintf(what, sizeof(what), "%s needs %s %s, but %s %s is needed as it is by:",
                     entry->name, d->name, dep.version, d->name, inst.version);
            if (deps_blockers(d->name, dep.version, entry->name, what) > 0) return WARP_ERR_EXIST;
            warp_info("%s needs %s %s (active: %s)", entry->name, d->name, dep.version, inst.version);
        } else {
            warp_info("%s needs %s %s", entry->name, d->name, dep.version);
        }
        int rc = install_entry(idx, &dep, have ? &inst : NULL);
        if (rc != WARP_OK) {
            warp_err("Dependency %s %s failed: not installing %s", d->name, dep.version, entry->name);
            return rc == WARP_ERR_EXIST ? rc : WARP_ERR_IO;
        }
    }
    return WARP_OK;
}

/* Install (or upgrade to) `entry`. `installed` is the currently active
 * version when upgrading, NULL for a fresh install. */
static int install_entry(const warp_index_t *idx, const warp_pkg_entry_t *entry,
                         const warp_installed_t *installed) {
    /* WARP installs prebuilt packages only: no build for this OS/CPU means no
     * install, never a download of someone else's binary or a local compile. */
    if (entry->no_build) {
        warp_err("'%s' has no build for %s", entry->name, warp_platform());
        if (entry->available[0]) warp_err("It is published for: %s", entry->available);
        warp_err("WARP installs prebuilt packages and does not compile anything");
        return WARP_ERR_NOENT;
    }
    /* An unhashed entry can't be verified after download — refuse it
     * outright instead of installing on trust alone. */
    if (!entry->sha256[0]) {
        warp_err("No SHA256 published for '%s' in the index", entry->name);
        warp_err("Refusing to install a package whose integrity can't be verified");
        return WARP_ERR_SIG;
    }
    if (entry->dep_count > 0) {
        if (dep_depth >= DEP_DEPTH) { warp_err("Dependency chain deeper than %d at %s", DEP_DEPTH, entry->name); return WARP_ERR_INVAL; }
        snprintf(dep_chain[dep_depth++], WARP_MAX_NAME, "%s", entry->name);
        int drc = install_deps(idx, entry);
        dep_depth--;
        if (drc != WARP_OK) return drc;
    }
    const warp_repo_t *repo = index_repo_of(idx, entry);
    print_entry_header(entry);

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), WARP_TMP_DIR "/warp-%s.warp", entry->name);

    int rc = WARP_ERR_NOENT;
    if (installed && entry->delta_count > 0)
        rc = fetch_via_delta(entry, repo, installed, tmp_path);
    if (rc != WARP_OK)
        rc = fetch_archive(entry, repo, repo_tracker(repo), tmp_path);
    if (rc != WARP_OK) return rc;
    warp_ok("SHA256 verified");

    /* An upgrade keeps the components the version being replaced left out. */
    g_prev_disabled[0] = g_last_disabled[0] = '\0';
    if (installed && installed->store_path[0])
        store_components_disabled(installed->store_path, g_prev_disabled, sizeof(g_prev_disabled));
    rc = install_archive(entry, tmp_path);
    if (rc != WARP_OK) return rc;

    warp_ok("%s: %s %s", installed ? "Upgraded" : "Installed", entry->name, entry->version);
    if (g_last_disabled[0])
        warp_info("%s: components left out: %s  (add one: warp install %s --with <name>)",
                  entry->name, g_last_disabled, entry->name);
    announce(entry, repo);
    return WARP_OK;
}

/* ── warp install <pkg>[@version] ────────────────────────────── */
int cmd_install(int argc, char **argv) {
    /* --with <part> / --without <part> (also "--with=<part>"), repeatable, pick
     * the optional components of the package; everything else is the package. */
    g_install_with[0] = g_install_without[0] = '\0';
    char *pos[argc > 0 ? (size_t)argc : 1];
    int npos = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i], *val = NULL;
        char *dst = NULL;
        if (!strncmp(a, "--with=", 7))            { dst = g_install_with;    val = a + 7; }
        else if (!strncmp(a, "--without=", 10))   { dst = g_install_without; val = a + 10; }
        else if (!strcmp(a, "--with") || !strcmp(a, "--without")) {
            dst = strcmp(a, "--without") == 0 ? g_install_without : g_install_with;
            if (i + 1 >= argc) { warp_err("%s needs a component name", a); return 1; }
            val = argv[++i];
        } else { pos[npos++] = argv[i]; continue; }
        if (!*val) { warp_err("%s needs a component name", a); return 1; }
        if (*dst) strncat(dst, " ", sizeof(g_install_with) - strlen(dst) - 1);
        strncat(dst, val, sizeof(g_install_with) - strlen(dst) - 1);
    }
    if (npos != 1) { warp_err("Usage: warp install <package>[@version] [--with <part>] [--without <part>]"); return 1; }
    const char *spec = pos[0];

    if (store_init() != WARP_OK) return 1;

    /* name@version (also repo/name@version): that release, next to what is there */
    const char *at = strchr(spec, '@');
    if (at) {
        const char *slash = strchr(spec, '/');
        const char *bare = slash && slash < at ? slash + 1 : spec;
        char name[WARP_MAX_NAME];
        size_t bl = (size_t)(at - bare);
        if (bl == 0 || bl >= sizeof(name) || !at[1]) { warp_err("Usage: warp install <package>@<version>"); return 1; }
        memcpy(name, bare, bl);
        name[bl] = '\0';
        const char *want = at + 1;
        if (!store_name_ok(name)) { warp_err("Bad package name: %s", name); return 1; }

        /* Already in the store: no download, just make it the active one. */
        warp_version_t *v; int n;
        store_versions(name, &v, &n);
        int have = 0;
        for (int i = 0; i < n; i++) if (strcmp(v[i].version, want) == 0) have = 1;
        if (have && !(*g_install_with || *g_install_without)) {
            free(v);
            if (store_switch(name, want) != WARP_OK) return 1;
            warp_ok("%s %s was already in the store: now active", name, want);
            return 0;
        }
        if (have) {
            /* That version with another set of components: unpack it anew. */
            for (int i = 0; i < n; i++)
                if (strcmp(v[i].version, want) == 0) {
                    char rm[768];
                    snprintf(rm, sizeof(rm), "rm -rf %.500s", v[i].path);
                    system(rm);
                }
        }
        free(v);

        warp_index_t idx;
        if (index_load(&idx, 0) != WARP_OK) { warp_err("Cannot load package index"); return 1; }
        warp_pkg_entry_t entry, latest;
        if (index_find(&idx, spec, &entry) != WARP_OK) {
            warp_err("%s %s is not published", name, want);
            warp_info("Published versions: warp versions %s", name);
            index_free(&idx);
            return 1;
        }
        int is_latest = index_find(&idx, name, &latest) == WARP_OK && strcmp(latest.version, entry.version) == 0;
        int rc = install_entry(&idx, &entry, NULL);
        index_free(&idx);
        if (rc != WARP_OK) return 1;
        /* An older release is chosen on purpose: keep `warp upgrade` from undoing it. */
        if (!is_latest && store_pin_set(name, entry.version) == WARP_OK)
            warp_info("Pinned at %s: 'warp upgrade' leaves it alone ('warp unpin %s' to release)", entry.version, name);
        return 0;
    }

    const char *name = spec;
    warp_installed_t info;
    if (store_is_installed(name, &info) && (*g_install_with || *g_install_without)) {
        /* The same version with another set of components: unpack it anew. */
        char rm[768];
        snprintf(rm, sizeof(rm), "rm -rf %.500s", info.store_path);
        system(rm);
    } else if (store_is_installed(name, &info)) {
        warp_warn("%s is already installed (version %s)", name, info.version);
        printf("  Use 'warp upgrade %s' to move to the latest version,\n", name);
        printf("  'warp install %s@<version>' for a specific one, or 'warp rollback %s'.\n", name, name);
        return 0;
    }

    warp_index_t idx;
    if (index_load(&idx, 0) != WARP_OK) {
        warp_err("Cannot load package index");
        return 1;
    }
    warp_pkg_entry_t entry;
    if (index_find(&idx, name, &entry) != WARP_OK) {
        warp_err("Package not found: %s", name);
        warp_info("Try: warp search %s", name);
        index_free(&idx);
        return 1;
    }
    int rc = install_entry(&idx, &entry, NULL);
    index_free(&idx);
    return rc == WARP_OK ? 0 : 1;
}

/* ── warp upgrade [pkg...] ───────────────────────────────────── */
static int installed_sha(const warp_installed_t *inst, char out[WARP_SHA256_HEX]) {
    char sha_path[600];
    snprintf(sha_path, sizeof(sha_path), "%s/sha256", inst->store_path);
    size_t n = 0;
    char *s = read_file(sha_path, &n);
    if (!s) return WARP_ERR_NOENT;
    s[strcspn(s, "\r\n")] = '\0';
    strncpy(out, s, WARP_SHA256_HEX - 1);
    out[WARP_SHA256_HEX - 1] = '\0';
    free(s);
    return WARP_OK;
}

int cmd_upgrade(int argc, char **argv) {
    if (store_init() != WARP_OK) return 1;

    warp_installed_t *list;
    int count;
    if (store_list(&list, &count) != WARP_OK) return 1;
    if (count == 0) {
        printf("  No packages installed.\n");
        return 0;
    }

    warp_index_t idx;
    if (index_load(&idx, 1) != WARP_OK) {
        warp_err("Cannot load package index");
        store_free_list(list, count);
        return 1;
    }

    /* A package that an active one needs at its current exact version waits:
     * the dependent may be upgraded in this run and ask for the new version
     * itself (moving the dependency along). Passes repeat while they make
     * progress; whatever still waits is kept and the reason printed. */
    int failed = 0, upgraded = 0, checked = 0, held = 0;
    char *state = calloc((size_t)count, 1);        /* 0 = to look at, 1 = done, 2 = waiting */
    for (int pass = 0, progress = 1; progress; pass++) {
        progress = 0;
        for (int i = 0; i < count; i++) {
            if (state[i] == 1) continue;
            if (argc > 0) {
                int wanted = 0;
                for (int a = 0; a < argc; a++) if (strcmp(argv[a], list[i].name) == 0) wanted = 1;
                if (!wanted) { state[i] = 1; continue; }
            }
            if (pass == 0) checked++;
            char pin[WARP_MAX_NAME];
            if (store_pin_get(list[i].name, pin, sizeof(pin))) {
                printf("  %-20s pinned at %s, left alone ('warp unpin %s' to release)\n", list[i].name, pin, list[i].name);
                state[i] = 1;
                continue;
            }
            warp_pkg_entry_t entry;
            if (index_find(&idx, list[i].name, &entry) != WARP_OK) {
                warp_warn("%s: not in any repository, skipping", list[i].name);
                state[i] = 1;
                continue;
            }
            if (entry.no_build) {
                warp_warn("%s: no build for %s in the index, keeping %s", list[i].name, warp_platform(), list[i].version);
                state[i] = 1;
                continue;
            }
            /* The active version may have moved since the list was read (a dependency of an earlier upgrade). */
            warp_installed_t cur = list[i];
            store_is_installed(cur.name, &cur);
            char have[WARP_SHA256_HEX] = "";
            installed_sha(&cur, have);
            if (strcmp(have, entry.sha256) == 0) {
                if (state[i] == 0) printf("  %-20s %s is up to date\n", list[i].name, entry.version);
                if (state[i] == 2) { upgraded++; progress = 1; }
                state[i] = 1;
                continue;
            }
            if (deps_blockers(cur.name, entry.version, NULL, NULL) > 0) { state[i] = 2; continue; }
            printf("  %-20s %s -> %s\n", list[i].name, list[i].version, entry.version);
            if (entry.release_notes[0]) {
                printf("    " WARP_BOLD "Release notes:" WARP_RESET " %s\n", entry.release_notes);
            }
            int rc = install_entry(&idx, &entry, &cur);
            if (rc == WARP_ERR_EXIST) { state[i] = 2; continue; }
            if (rc == WARP_OK) upgraded++; else failed++;
            state[i] = 1;
            progress = 1;
        }
    }
    for (int i = 0; i < count; i++) {
        if (state[i] != 2) continue;
        warp_pkg_entry_t entry;
        index_find(&idx, list[i].name, &entry);
        char what[3 * WARP_MAX_NAME + 64];
        snprintf(what, sizeof(what), "%s: kept at %s, %s is published, but it is needed as it is by:",
                 list[i].name, list[i].version, entry.version);
        if (deps_blockers(list[i].name, entry.version, NULL, what) == 0)
            warp_err("%s: kept at %s (its dependencies conflict, see above)", list[i].name, list[i].version);
        held++;
    }
    free(state);
    if (argc > 0 && checked == 0)
        warp_warn("None of the named packages are installed");

    index_free(&idx);
    store_free_list(list, count);
    if (upgraded || failed || held)
        printf("\n  %d upgraded, %d failed\n\n", upgraded, failed);
    if (held) printf("  %d held back by the packages that need them\n\n", held);
    return failed ? 1 : 0;
}

/* ── warp repo list|add|remove|enable|disable|init ───────────── */
static void repo_usage(void) {
    warp_err("Usage: warp repo list");
    warp_err("       warp repo add <name> <url> --pubkey <hex64> [--mirror <url>]...");
    warp_err("       warp repo remove|enable|disable <name>");
    warp_err("       warp repo init <dir> [--name <n>] [--key <priv>] [--url <base>] [--expires-days <N>]");
    warp_err("                      [--split-keys]");
    warp_err("       warp repo rotate-index-key <dir> --root-key <root.key> [--expires-days <N>]");
}

static int repo_name_ok(const char *n) {
    if (!*n || strlen(n) >= WARP_REPO_NAME) return 0;
    for (const char *p = n; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) return 0;
    return 1;
}

static int cmd_repo_init(int argc, char **argv);
static int cmd_repo_rotate_index_key(int argc, char **argv);

int cmd_repo(int argc, char **argv) {
    if (argc < 1) { repo_usage(); return 1; }
    warp_repo_t repos[WARP_MAX_REPOS];
    int count = 0;
    repos_load(repos, &count);

    if (strcmp(argv[0], "init") == 0)
        return cmd_repo_init(argc - 1, argv + 1);

    if (strcmp(argv[0], "rotate-index-key") == 0)
        return cmd_repo_rotate_index_key(argc - 1, argv + 1);

    if (strcmp(argv[0], "list") == 0 || strcmp(argv[0], "ls") == 0) {
        printf("\n  " WARP_BOLD "%-12s %-8s %s" WARP_RESET "\n\n", "Repository", "State", "Mirrors / key");
        for (int i = 0; i < count; i++) {
            char key[65];
            for (int k = 0; k < 32; k++) sprintf(key + 2 * k, "%02x", repos[i].pubkey[k]);
            printf("  " WARP_CYAN "%-12s" WARP_RESET " %-8s %s%s\n", repos[i].name,
                   repos[i].enabled ? WARP_GREEN "on" WARP_RESET "      " : WARP_YELLOW "off" WARP_RESET "     ",
                   repos[i].mirrors[0], repos[i].builtin ? "  (built-in)" : "");
            for (int m = 1; m < repos[i].mirror_count; m++)
                printf("  %-12s %-8s %s\n", "", "", repos[i].mirrors[m]);
            printf("  %-12s %-8s key %.16s...\n", "", "", key);
        }
        printf("\n");
        return 0;
    }

    if (strcmp(argv[0], "add") == 0) {
        if (argc < 3) { repo_usage(); return 1; }
        const char *name = argv[1];
        if (!repo_name_ok(name)) { warp_err("Repository name must be [a-z0-9_-]"); return 1; }
        if (repos_find(repos, count, name)) { warp_err("Repository '%s' already exists", name); return 1; }
        if (count >= WARP_MAX_REPOS) { warp_err("Too many repositories"); return 1; }

        warp_repo_t r;
        memset(&r, 0, sizeof(r));
        strncpy(r.name, name, sizeof(r.name) - 1);
        strncpy(r.mirrors[r.mirror_count++], argv[2], WARP_MAX_URL - 1);
        r.enabled = 1;
        int have_key = 0;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--pubkey") == 0 && i + 1 < argc) {
                size_t klen = 0;
                if (warp_hex_decode(argv[++i], r.pubkey, 32, &klen) != WARP_OK || klen != 32) {
                    warp_err("--pubkey must be 64 hex characters (Ed25519 public key)");
                    return 1;
                }
                have_key = 1;
            } else if (strcmp(argv[i], "--pubkey-file") == 0 && i + 1 < argc) {
                size_t n = 0;
                char *hex = read_file(argv[++i], &n);
                size_t klen = 0;
                if (!hex || warp_hex_decode(hex, r.pubkey, 32, &klen) != WARP_OK || klen != 32) {
                    warp_err("Cannot read a 32-byte hex public key from %s", argv[i]);
                    free(hex);
                    return 1;
                }
                free(hex);
                have_key = 1;
            } else if (strcmp(argv[i], "--mirror") == 0 && i + 1 < argc) {
                if (r.mirror_count < WARP_MAX_MIRRORS)
                    strncpy(r.mirrors[r.mirror_count++], argv[++i], WARP_MAX_URL - 1);
                else { warp_err("At most %d mirrors per repository", WARP_MAX_MIRRORS); return 1; }
            } else {
                repo_usage();
                return 1;
            }
        }
        if (!have_key) {
            warp_err("A repository needs the public key its index is signed with (--pubkey <hex>)");
            warp_err("Unsigned repositories are not supported: every mirror is untrusted by design");
            return 1;
        }
        repos[count++] = r;
        if (repos_save(repos, count) != WARP_OK) {
            warp_err("Cannot write %s (Permission denied? Run with sudo)", WARP_REPOS_CONF);
            return 1;
        }
        warp_ok("Added repository '%s' (%d mirror%s)", name, r.mirror_count, r.mirror_count > 1 ? "s" : "");
        printf("  Run 'warp update' to fetch its index.\n");
        return 0;
    }

    if (strcmp(argv[0], "remove") == 0 || strcmp(argv[0], "enable") == 0 || strcmp(argv[0], "disable") == 0) {
        if (argc < 2) { repo_usage(); return 1; }
        int at = -1;
        for (int i = 0; i < count; i++) if (strcmp(repos[i].name, argv[1]) == 0) at = i;
        if (at < 0) { warp_err("No such repository: %s", argv[1]); return 1; }
        if (strcmp(argv[0], "remove") == 0) {
            if (repos[at].builtin) { warp_err("The built-in repository can be disabled but not removed"); return 1; }
            for (int i = at; i + 1 < count; i++) repos[i] = repos[i + 1];
            count--;
        } else {
            repos[at].enabled = strcmp(argv[0], "enable") == 0;
        }
        if (repos_save(repos, count) != WARP_OK) {
            warp_err("Cannot write %s (Permission denied? Run with sudo)", WARP_REPOS_CONF);
            return 1;
        }
        warp_ok("%s: %s", argv[0], argv[1]);
        return 0;
    }

    repo_usage();
    return 1;
}

/* ── warp remove <pkg> ───────────────────────────────────────── */
int cmd_remove(int argc, char **argv) {
    const char *name = NULL;
    int force = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0) force = 1;
        else if (!name) name = argv[i];
    }
    if (!name) { warp_err("Usage: warp remove <package> [--force]"); return 1; }

    if (!store_is_installed(name, NULL)) {
        warp_err("Not installed: %s", name);
        return 1;
    }

    char what[WARP_MAX_NAME + 64];
    snprintf(what, sizeof(what), "%s is needed by:", name);
    if (deps_blockers(name, NULL, NULL, force ? NULL : what) > 0) {
        if (!force) {
            warp_err("Not removed. Remove those first, or 'warp remove %s --force' to break them", name);
            return 1;
        }
        warp_warn("Removing %s although other packages need it (--force)", name);
    }

    if (store_remove(name) != WARP_OK) return 1;
    warp_ok("Removed: %s", name);
    return 0;
}

/* ── warp list ───────────────────────────────────────────────── */
int cmd_list(int argc, char **argv) {
    (void)argc; (void)argv;
    warp_installed_t *list;
    int count;
    if (store_list(&list, &count) != WARP_OK) return 1;

    if (count == 0) {
        printf("  No packages installed.\n");
        printf("  Try: warp search <query>\n");
        return 0;
    }

    printf("\n  " WARP_BOLD "Installed packages:" WARP_RESET "\n\n");
    printf("  %-20s %-12s %s\n", "Package", "Version", "Store ID");
    printf("  %-20s %-12s %s\n", "-------", "-------", "--------");
    for (int i = 0; i < count; i++) {
        char pin[WARP_MAX_NAME];
        printf("  " WARP_GREEN "%-20s" WARP_RESET " %-12s %s%s\n",
               list[i].name, list[i].version, list[i].hash12,
               store_pin_get(list[i].name, pin, sizeof(pin)) ? "  " WARP_YELLOW "[pinned]" WARP_RESET : "");
    }
    printf("\n");
    store_free_list(list, count);
    return 0;
}

/* ── warp search <query> ─────────────────────────────────────── */
int cmd_search(int argc, char **argv) {
    const char *query = argc > 0 ? argv[0] : "";

    warp_index_t idx;
    if (index_load(&idx, 0) != WARP_OK) {
        warp_err("Cannot load package index");
        return 1;
    }

    if (idx.count == 0) {
        printf("  Index is empty.\n");
        index_free(&idx);
        return 0;
    }

    warp_pkg_entry_t *results;
    int count;
    index_search(&idx, query, &results, &count);

    if (count == 0) {
        printf("  No packages matching '%s'\n", query);
    } else {
        printf("\n  " WARP_BOLD "%-20s %-12s %s" WARP_RESET "\n\n",
               "Package", "Version", "Description");
        for (int i = 0; i < count; i++) {
            /* Mark installed */
            char nb[96];
            snprintf(nb, sizeof(nb), WARP_YELLOW " [no build for %s]" WARP_RESET, warp_platform());
            const char *marker = results[i].no_build
                                  ? nb
                                  : store_is_installed(results[i].name, NULL)
                                  ? WARP_GREEN " [installed]" WARP_RESET : "";
            printf("  " WARP_CYAN "%-20s" WARP_RESET " %-12s %s%s\n",
                   results[i].name, results[i].version,
                   results[i].description, marker);
        }
        printf("\n");
    }

    free(results);
    index_free(&idx);
    return 0;
}

/* ── warp rollback <pkg> ─────────────────────────────────────── */
int cmd_rollback(int argc, char **argv) {
    if (argc < 1) { warp_err("Usage: warp rollback <package>"); return 1; }
    const char *name = argv[0];

    if (store_rollback(name) != WARP_OK) return 1;
    deps_warn_active(name);
    warp_ok("Rolled back: %s", name);
    return 0;
}

/* ── warp info <pkg> ─────────────────────────────────────────── */
int cmd_info(int argc, char **argv) {
    if (argc < 1) { warp_err("Usage: warp info <package>"); return 1; }
    const char *name = argv[0];

    /* Show installed info */
    warp_installed_t inst;
    int installed = store_is_installed(name, &inst);
    if (installed) {
        printf("\n  " WARP_BOLD "%s" WARP_RESET " [installed]\n", name);
        printf("  Version:    %s\n", inst.version);
        printf("  Store ID:   %s\n", inst.hash12);
        printf("  Store path: %s\n", inst.store_path);
        char comps[512];
        if (store_components_report(inst.store_path, comps, sizeof(comps)) == WARP_OK)
            printf("  Components:  %s\n", comps);
        printf("\n");
    }

    /* Show index info */
    warp_index_t idx;
    if (index_load(&idx, 0) == WARP_OK) {
        warp_pkg_entry_t entry;
        if (index_find(&idx, name, &entry) == WARP_OK) {
            if (!installed) printf("\n  " WARP_BOLD "%s" WARP_RESET "\n", name);
            printf("  Latest:     %s\n", entry.version);
            if (entry.license[0]) printf("  License:    %s  (warp license %s)\n", entry.license, name);
            if (entry.no_build) {
                printf("  Build:      none for %s (published for: %s)\n\n", warp_platform(),
                       entry.available[0] ? entry.available : "?");
            } else {
                printf("  Platform:   %s\n", entry.platform[0] ? entry.platform : warp_platform());
                printf("  Size:       %.1f KB\n", (double)entry.size / 1024.0);
                printf("  SHA256:     %.16s...\n", entry.sha256);
                printf("  URL:        %s\n\n", entry.url);
            }
            if (entry.release_notes[0]) {
                printf("  " WARP_BOLD "Release notes:" WARP_RESET "\n");
                printf("  %s\n\n", entry.release_notes);
            }
        } else if (!installed) {
            warp_err("Package not found: %s", name);
        }
        index_free(&idx);
    }

    return installed ? 0 : 1;
}

/* ── warp update ─────────────────────────────────────────────── */
int cmd_update(int argc, char **argv) {
    (void)argc; (void)argv;
    if (store_init() != WARP_OK) return 1;
    warp_index_t idx;
    if (index_load(&idx, 1) != WARP_OK) return 1;
    int failed = idx.refresh_failed;
    int latest = 0;
    for (int i = 0; i < idx.count; i++) if (!idx.entries[i].versioned) latest++;
    warp_ok("Index updated: %d packages available", latest);
    index_free(&idx);
    /* Packages from the repositories that did refresh stay usable, but a
     * script or CI must still see that some repository was not updated. */
    if (failed) {
        warp_err("%d repositor%s could not be updated (see above)", failed, failed == 1 ? "y" : "ies");
        return 1;
    }
    return 0;
}

/* ── warp keygen [priv pub] ──────────────────────────────────── */
int cmd_keygen(int argc, char **argv) {
    const char *priv = argc > 0 ? argv[0] : "/root/.warp-privkey.hex";
    const char *pub  = argc > 1 ? argv[1] : "/root/.warp-pubkey.hex";
    printf("\n  Generating Ed25519 keypair...\n\n");
    if (warp_keygen(priv, pub) != WARP_OK) {
        warp_err("keygen failed");
        return 1;
    }
    printf("\n");
    warp_ok("Private key: %s", priv);
    warp_ok("Public key:  %s", pub);
    printf("\n  " WARP_YELLOW "Keep the private key secure!" WARP_RESET "\n");
    printf("  Paste the C array above into src/crypto.c\n\n");
    return 0;
}

/* ── warp sign <file> [privkey_hex] ──────────────────────────── */
int cmd_sign(int argc, char **argv) {
    if (argc < 1) { warp_err("Usage: warp sign <file> [privkey_hex]"); return 1; }
    const char *path = argv[0];
    const char *priv = argc > 1 ? argv[1] : "/root/.warp-privkey.hex";

    if (!path_exists(path)) {
        warp_err("File not found: %s", path);
        return 1;
    }

    char sig[128];
    if (warp_sign_file(path, priv, sig) != WARP_OK) {
        warp_err("Signing failed (missing/invalid private key at %s?)", priv);
        return 1;
    }

    char sig_path[768];
    snprintf(sig_path, sizeof(sig_path), "%s.sig", path);
    FILE *f = fopen(sig_path, "w");
    if (!f) {
        warp_err("Cannot write signature file: %s", sig_path);
        return 1;
    }
    fprintf(f, "%s\n", sig);
    fclose(f);

    warp_ok("Signed: %s", path);
    printf("  Signature file: %s\n", sig_path);
    printf("  Signature:      %s\n\n", sig);
    return 0;
}

/* ── node (seed / volunteer / stats) ─────────────────────────── */

/* "10G", "10.46G", "500M", "all" → bytes or unlimited. Returns 0 on success. */
static int parse_limit(const char *s, size_t *bytes, int *unlimited) {
    if (!s || !*s) return -1;
    if (strcasecmp(s, "all") == 0 || strcasecmp(s, "unlimited") == 0) {
        *unlimited = 1;
        return 0;
    }
    if (!((s[0] >= '0' && s[0] <= '9') || s[0] == '.')) return -1;
    size_t v = warp_parse_size(s);
    if (v == 0) return -1;
    *bytes = v;
    *unlimited = 0;
    return 0;
}

/* "46", "all" → package limit, 0 = no limit. Returns 0 on success. */
static int parse_count(const char *s, size_t *out) {
    if (!s || !*s) return -1;
    if (strcasecmp(s, "all") == 0 || strcasecmp(s, "unlimited") == 0) { *out = 0; return 0; }
    char *end;
    unsigned long v = strtoul(s, &end, 10);
    if (*end || v == 0) return -1;
    *out = (size_t)v;
    return 0;
}

/* Save the config and tell a running node to pick it up. */
static int apply_config(const warp_seed_config_t *cfg) {
    if (store_init() != WARP_OK) return 1;
    if (seed_config_save(cfg) != WARP_OK) {
        warp_err("Cannot write %s (try with sudo)", WARP_SEED_CONF);
        return 1;
    }
    return 0;
}

static void poke_running_node(void) {
    if (p2p_node_signal(SIGHUP) == WARP_OK)
        warp_ok("A running node picked up the new settings");
}

/* Run the node in the foreground; "already running" is not a failure. */
/* The port this machine's node uses: the one saved with --port, else the default. */
int node_port(void) {
    warp_seed_config_t c;
    seed_config_load(&c);
    return c.port > 0 ? c.port : WARP_PEER_PORT;
}

static int run_node(warp_seed_config_t *cfg, int port) {
    int rc = p2p_node_run(cfg, port);
    return (rc == WARP_OK || rc == WARP_ERR_EXIST) ? 0 : 1;
}

/* ── warp seed [--port N] [--cert <cert.json>] ──────────────────── */

/* Where the node's certificate lives, for GET /cert; owned by p2p.c, set here
 * from --cert and held only for the life of this process. */
extern char g_seed_cert_path[512];

int cmd_seed(int argc, char **argv) {
    int port = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--cert") == 0 && i + 1 < argc)
            snprintf(g_seed_cert_path, sizeof(g_seed_cert_path), "%s", argv[++i]);
    }

    warp_seed_config_t cfg;
    seed_config_load(&cfg);          /* defaults when there is no file yet */
    if (port > 0 && port != cfg.port) {      /* --port is remembered, so installs announce the same one */
        cfg.port = port;
        if (access(WARP_SEED_CONF, F_OK) == 0) seed_config_save(&cfg);
    }
    if (port <= 0) port = cfg.port > 0 ? cfg.port : WARP_PEER_PORT;

    warp_installed_t *list;
    int count;
    int have_pkgs = (store_list(&list, &count) == WARP_OK && count > 0);
    if (have_pkgs) {
        printf("\n  " WARP_BOLD "Seeding %d package(s):" WARP_RESET "\n", count);
        for (int i = 0; i < count; i++)
            printf("  " WARP_GREEN "  %-20s" WARP_RESET " %s\n", list[i].name, list[i].version);
        printf("\n");
        store_free_list(list, count);
    } else if (!cfg.volunteer) {
        warp_warn("No packages installed — nothing to seed");
        return 0;
    }

    if (cfg.volunteer)
        warp_info("Volunteer mode is on: this node also caches rarely seeded packages");

    if (g_seed_cert_path[0] && !path_exists(g_seed_cert_path))
        warp_warn("Certificate %s is not readable — /cert will answer 404", g_seed_cert_path);

    if (!cfg.consent_asked && stats_ask_consent(&cfg))
        seed_config_save(&cfg);

    return run_node(&cfg, port);
}

/* ── warp volunteer [flags] ──────────────────────────────────── */
int cmd_volunteer(int argc, char **argv) {
    warp_seed_config_t cfg;
    int have_cfg = (seed_config_load(&cfg) == WARP_OK);
    int do_setup = !have_cfg;
    int port     = 0;
    int disable  = 0, status = 0, no_start = 0;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        int more = (i + 1 < argc);
        if      (strcmp(a, "--setup") == 0)    do_setup = 1;
        else if (strcmp(a, "--status") == 0)   status = 1;
        else if (strcmp(a, "--no-start") == 0) no_start = 1;
        else if (strcmp(a, "--enable") == 0)   { cfg.volunteer = 1; do_setup = 0; }
        else if (strcmp(a, "--disable") == 0)  disable = 1;
        else if (strcmp(a, "--no-serve") == 0) { cfg.serve = 0; do_setup = 0; }
        else if (strcmp(a, "--cheap-sd") == 0) { cfg.cheap_sd = 1; do_setup = 0; }
        else if (strcmp(a, "--quota") == 0 && more) {
            if (parse_limit(argv[++i], &cfg.quota_bytes, &cfg.unlimited) != 0) {
                warp_err("Bad --quota value. Examples: 10G, 10.46G, 500M, all");
                return 1;
            }
            do_setup = 0;
        } else if (strcmp(a, "--packages") == 0 && more) {
            if (parse_count(argv[++i], &cfg.max_packages) != 0) {
                warp_err("Bad --packages value. Examples: 46, all");
                return 1;
            }
            do_setup = 0;
        } else if (strcmp(a, "--reserve") == 0 && more) {
            size_t v = warp_parse_size(argv[++i]);
            if (v == 0) { warp_err("Bad --reserve value. Example: 2G"); return 1; }
            cfg.reserve_bytes = v;
            do_setup = 0;
        } else if (strcmp(a, "--monthly") == 0 && more) {
            cfg.monthly_limit_bytes = warp_parse_size(argv[++i]);
        } else if (strcmp(a, "--port") == 0 && more) {
            port = atoi(argv[++i]);
        } else {
            warp_err("Unknown option: %s", a);
            return 1;
        }
    }

    if (status) {
        stats_print_local(&cfg);
        char lim[32];
        if (cfg.monthly_limit_bytes) warp_fmt_size(cfg.monthly_limit_bytes, lim, sizeof(lim));
        else snprintf(lim, sizeof(lim), "unlimited");
        printf("  Monthly cap:    %s\n  Disk kept free: %.2f GB\n\n", lim,
               (double)(cfg.reserve_bytes ? cfg.reserve_bytes : WARP_RESERVE_DEFAULT) / 1073741824.0);
        return 0;
    }

    if (disable) {
        cfg.volunteer = 0;
        if (apply_config(&cfg) != 0) return 1;
        warp_ok("Volunteer mode off — the node keeps seeding what you installed");
        poke_running_node();
        return 0;
    }

    if (do_setup) {
        printf("\n  " WARP_BOLD "WARP Volunteer Setup" WARP_RESET "\n\n");
        printf("  A volunteer node also caches rarely seeded packages and shares them.\n");
        printf("  You decide how much disk it may use and how many packages it keeps.\n\n");

        char inp[64];

        cfg.quota_bytes = 0; cfg.unlimited = 0;
        for (;;) {
            printf("  Disk for the volunteer cache [10G, 10.46G, 500M or 'all']: ");
            fflush(stdout);
            if (!fgets(inp, sizeof(inp), stdin)) return 1;
            inp[strcspn(inp, "\r\n")] = '\0';
            if (parse_limit(inp, &cfg.quota_bytes, &cfg.unlimited) == 0) break;
            printf("  " WARP_RED "Invalid size." WARP_RESET " Try 10G, 10.46G, 500M or all.\n");
        }

        printf("  How many packages at most [number, Enter = no limit]: ");
        fflush(stdout);
        if (!fgets(inp, sizeof(inp), stdin)) return 1;
        inp[strcspn(inp, "\r\n")] = '\0';
        cfg.max_packages = 0;
        if (inp[0] && parse_count(inp, &cfg.max_packages) != 0) {
            warp_warn("Not a number — no package limit");
            cfg.max_packages = 0;
        }

#if defined(__linux__) && !defined(__ANDROID__)
        /* /tmp is RAM only on some Linux systems; on macOS and in Termux it is disk, so no question there. */
        printf("  Cheap SD-card mode? (volunteer cache in RAM /tmp, saves flash wear) [y/N]: ");
        fflush(stdout);
        if (!fgets(inp, sizeof(inp), stdin)) return 1;
        cfg.cheap_sd = (inp[0] == 'y' || inp[0] == 'Y');
#else
        cfg.cheap_sd = 0;
#endif

        printf("  Serve files to peers? (slow internet: answer n) [Y/n]: ");
        fflush(stdout);
        if (!fgets(inp, sizeof(inp), stdin)) return 1;
        cfg.serve = !(inp[0] == 'n' || inp[0] == 'N');

        printf("  Monthly upload limit [e.g. 50G, Enter = unlimited]: ");
        fflush(stdout);
        if (!fgets(inp, sizeof(inp), stdin)) return 1;
        inp[strcspn(inp, "\r\n")] = '\0';
        cfg.monthly_limit_bytes = (inp[0] && inp[0] != '0') ? warp_parse_size(inp) : 0;

        time_t now = time(NULL);
        strftime(cfg.month_tag, sizeof(cfg.month_tag), "%Y-%m", localtime(&now));
        cfg.volunteer = 1;
    }

    if (!cfg.unlimited && cfg.quota_bytes == 0) {
        warp_err("No size limit set. Use --quota 10G (or 10.46G, or all) or run --setup.");
        return 1;
    }
    cfg.volunteer = 1;

    if (!cfg.consent_asked) stats_ask_consent(&cfg);

    if (port > 0) cfg.port = port;
    else port = cfg.port > 0 ? cfg.port : WARP_PEER_PORT;
    if (apply_config(&cfg) != 0) return 1;
    warp_ok("Config saved: %s", WARP_SEED_CONF);

    if (p2p_node_signal(0) == WARP_OK) {
        poke_running_node();
        return 0;
    }
    if (no_start) return 0;      /* config only: the seed service starts the node */

    printf("\n  " WARP_BOLD "Starting volunteer mode" WARP_RESET "\n");
    char q[32];
    if (cfg.unlimited) snprintf(q, sizeof(q), "unlimited");
    else               warp_fmt_size(cfg.quota_bytes, q, sizeof(q));
    printf("  Disk:     %s\n", q);
    if (cfg.max_packages) printf("  Packages: up to %zu\n", cfg.max_packages);
    else                  printf("  Packages: no limit\n");
    printf("  Serving:  %s\n", cfg.serve ? "yes" : "no (cache only)");
    printf("  Cheap SD: %s\n\n", cfg.cheap_sd ? "yes" : "no");

    if (cfg.cheap_sd) seed_config_load(&cfg);   /* applies the RAM cache path */
    return run_node(&cfg, port);
}

/* ── warp stats [--what|--consent|--no-stats|--reset-id|--offline] ─ */
int cmd_stats(int argc, char **argv) {
    warp_seed_config_t cfg;
    int have_cfg = (seed_config_load(&cfg) == WARP_OK);
    int offline = 0;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--what") == 0) {
            stats_print_disclosure(&cfg);
            return 0;
        } else if (strcmp(a, "--consent") == 0) {
            if (!isatty(STDIN_FILENO)) {
                stats_print_disclosure(&cfg);
                warp_err("The question needs a terminal. Run 'warp stats --consent' there.");
                return 1;
            }
            stats_ask_consent(&cfg);
            if (apply_config(&cfg) != 0) return 1;
            poke_running_node();
            return 0;
        } else if (strcmp(a, "--no-stats") == 0) {
            cfg.stats_consent = 0;
            cfg.consent_asked = 1;
            if (apply_config(&cfg) != 0) return 1;
            warp_ok("Statistics are off — nothing is sent to the tracker");
            poke_running_node();
            return 0;
        } else if (strcmp(a, "--reset-id") == 0) {
            cfg.node_id[0] = '\0';
            stats_ensure_node_id(&cfg);
            if (apply_config(&cfg) != 0) return 1;
            warp_ok("New anonymous node id: %s", cfg.node_id);
            poke_running_node();
            return 0;
        } else if (strcmp(a, "--offline") == 0) {
            offline = 1;
        } else {
            warp_err("Unknown option: %s", a);
            return 1;
        }
    }

    (void)have_cfg;
    stats_print_local(&cfg);
    if (!offline && stats_fetch_network() != WARP_OK)
        warp_warn("Tracker unreachable — showing the last data we have");
    stats_print_network();
    return 0;
}

/* ── warp verify <file> --pubkey <hex> [--sig <file>] ──────────── */
int cmd_verify(int argc, char **argv) {
    const char *file = NULL, *sigfile = NULL, *pubhex = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--pubkey") == 0 && i + 1 < argc) pubhex = argv[++i];
        else if (strcmp(argv[i], "--sig") == 0 && i + 1 < argc) sigfile = argv[++i];
        else if (!file) file = argv[i];
        else { file = NULL; break; }
    }
    if (!file || !pubhex) {
        warp_err("Usage: warp verify <file> --pubkey <hex64> [--sig <file>]   (default signature file: <file>.sig)");
        return 1;
    }
    uint8_t pub[32];
    size_t plen = 0;
    if (warp_hex_decode(pubhex, pub, sizeof(pub), &plen) != WARP_OK || plen != 32) {
        warp_err("--pubkey must be 64 hex characters (Ed25519 public key)");
        return 1;
    }
    char sig_path[1024];
    if (!sigfile) { snprintf(sig_path, sizeof(sig_path), "%s.sig", file); sigfile = sig_path; }

    size_t dlen = 0, slen = 0;
    char *data = read_file(file, &dlen);
    char *sig = read_file(sigfile, &slen);
    if (!data || !sig) {
        warp_err("Cannot read %s", !data ? file : sigfile);
        free(data); free(sig);
        return 1;
    }
    /* the signed bytes are exactly the file, including any NUL it may contain */
    uint8_t raw[64];
    size_t rawlen = 0;
    int rc = (warp_base64_decode(sig, raw, &rawlen) == WARP_OK && rawlen == 64)
                 ? warp_ed25519_verify((const uint8_t *)data, dlen, raw, pub) : WARP_ERR_SIG;
    free(data); free(sig);
    if (rc != WARP_OK) { warp_err("Signature does NOT match: %s", file); return 1; }
    warp_ok("Signature OK: %s", file);
    return 0;
}

/* ── warp pubkey <private-key-file> ───────────────────────────── */
int cmd_pubkey(int argc, char **argv) {
    if (argc != 1) { warp_err("Usage: warp pubkey <private-key-file>"); return 1; }
    uint8_t pub[32];
    if (warp_pubkey_of(argv[0], pub) != WARP_OK) { warp_err("Cannot read a 32-byte hex private key from %s", argv[0]); return 1; }
    for (int i = 0; i < 32; i++) printf("%02x", pub[i]);
    printf("\n");
    return 0;
}

/* ── warp sha256 <file>... ────────────────────────────────────── */
int cmd_sha256(int argc, char **argv) {
    if (argc < 1) { warp_err("Usage: warp sha256 <file>..."); return 1; }
    int bad = 0;
    for (int i = 0; i < argc; i++) {
        char hex[WARP_SHA256_HEX];
        if (warp_sha256_file(argv[i], hex) != WARP_OK) { warp_err("Cannot read %s", argv[i]); bad = 1; continue; }
        printf("%s  %s\n", hex, argv[i]);
    }
    return bad;
}

/* ── warp pack <dir> ─────────────────────────────────────────── */
int cmd_pack(int argc, char **argv) {
    int use_zstd = 0;
    const char *dir = NULL;
    const char *out_file = NULL;

    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--zstd")) {
            use_zstd = 1;
        } else if (!strcmp(argv[i], "-o") || !strcmp(argv[i], "--output")) {
            if (i + 1 >= argc) { warp_err("%s needs a file path", argv[i]); return 1; }
            out_file = argv[++i];
        } else if (!dir) {
            dir = argv[i];
        } else {
            warp_err("Usage: warp pack <directory> [--zstd] [-o <out.warp>]");
            return 1;
        }
    }
    if (!dir) { warp_err("Usage: warp pack <directory> [--zstd] [-o <out.warp>]"); return 1; }

    if (use_zstd && system("command -v zstd >/dev/null 2>&1") != 0) {
        warp_err("zstd compression requested but 'zstd' command not found in PATH");
        return 1;
    }

    if (!path_exists(dir)) {
        warp_err("Directory not found: %s", dir);
        return 1;
    }

    /* Check manifest exists */
    char manifest_path[512];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.json", dir);
    if (!path_exists(manifest_path)) {
        warp_err("manifest.json not found in %s", dir);
        return 1;
    }

    /* Read name/version from manifest */
    size_t mlen;
    char *ms = read_file(manifest_path, &mlen);
    if (!ms) { warp_err("Cannot read manifest.json"); return 1; }

    json_t *jm = json_parse(ms);
    free(ms);
    char pkg_name[WARP_MAX_NAME], pkg_ver[WARP_MAX_NAME];
    strncpy(pkg_name, json_str(jm, "name",    "unknown"), WARP_MAX_NAME-1);
    strncpy(pkg_ver,  json_str(jm, "version", "0.0.0"),   WARP_MAX_NAME-1);
    pkg_name[WARP_MAX_NAME-1] = pkg_ver[WARP_MAX_NAME-1] = '\0';
    json_free(jm); jm = NULL;

    char out_name[512];
    if (out_file) {
        snprintf(out_name, sizeof(out_name), "%s", out_file);
    } else {
        snprintf(out_name, sizeof(out_name), "%s-%s-%s.warp", pkg_name, pkg_ver, warp_archive_tag());
    }

    /* Create archive (tar.gz or tar.zst) */
    char files_dir[512];
    snprintf(files_dir, sizeof(files_dir), "%s/files", dir);
    int has_files_dir = path_exists(files_dir);
    char cmd[1024];
    if (use_zstd) {
        if (has_files_dir) {
            snprintf(cmd, sizeof(cmd),
                     "tar -cf - -C '%s' manifest.json files/ | zstd -q -f -T0 -o '%s'",
                     dir, out_name);
        } else {
            snprintf(cmd, sizeof(cmd),
                     "tar -cf - -C '%s' . | zstd -q -f -T0 -o '%s'",
                     dir, out_name);
        }
    } else {
        if (has_files_dir) {
            snprintf(cmd, sizeof(cmd),
                     "tar -czf '%s' -C '%s' manifest.json files/",
                     out_name, dir);
        } else {
            snprintf(cmd, sizeof(cmd),
                     "tar -czf '%s' -C '%s' .",
                     out_name, dir);
        }
    }
    if (system(cmd) != 0) {
        json_free(jm);
        warp_err("Failed to create archive");
        return 1;
    }

    /* Compute and print sha256 */
    char sha256[WARP_SHA256_HEX];
    warp_sha256_file(out_name, sha256);
    long sz = file_size(out_name);

    warp_ok("Created: %s", out_name);
    printf("  SHA256: %s\n", sha256);
    printf("  Size:   %ld bytes\n\n", sz);
    printf("  Add to index.json:\n");
    printf("  \"%s\": {\n", pkg_name);
    printf("    \"version\": \"%s\",\n", pkg_ver);
    printf("    \"description\": \"...\",\n");
    printf("    \"license\": \"SPDX-ID\",\n");
    printf("    \"sha256\": \"%s\",\n", sha256);
    printf("    \"size\": %ld,\n", sz);
    printf("    \"url\": \"https://github.com/KEYTRON/K1OS/releases/download/packages/%s\"\n", out_name);
    printf("  }\n\n");

    return 0;
}

/* ════════════════════════════════════════════════════════════════
 * 0.4.14: built-in repository publishing — `warp repo init` and
 * `warp publish`. Everything happens in C: keygen, repo.conf, the
 * signed index.json with a monotonic index_version and expiry, and
 * optional per-version release notes that the client shows.
 * ════════════════════════════════════════════════════════════════ */

/* ── JSON helpers for writing index.json ─────────────────────── */

/* Escape a string for JSON output (handles ", \, and control chars). */
static void json_escape_to(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (const char *p = in; *p && j + 7 < cap; p++) {
        switch (*p) {
            case '"':  out[j++] = '\\'; out[j++] = '"';  break;
            case '\\': out[j++] = '\\'; out[j++] = '\\'; break;
            case '\n': out[j++] = '\\'; out[j++] = 'n';  break;
            case '\r': out[j++] = '\\'; out[j++] = 'r';  break;
            case '\t': out[j++] = '\\'; out[j++] = 't';  break;
            default:
                if ((unsigned char)*p < 0x20) {
                    j += (size_t)snprintf(out + j, cap - j, "\\u%04x", (unsigned char)*p);
                } else {
                    out[j++] = *p;
                }
        }
    }
    out[j] = '\0';
}

/* Growable string buffer for building JSON output. */
typedef struct { char *data; size_t len, cap; } strbuf_t;

static void sb_init(strbuf_t *sb) {
    sb->cap = 4096;
    sb->data = malloc(sb->cap);
    sb->len = 0;
    if (sb->data) sb->data[0] = '\0';
}

static void sb_puts(strbuf_t *sb, const char *s) {
    size_t n = strlen(s);
    if (sb->len + n + 1 > sb->cap) {
        sb->cap = (sb->len + n + 1) * 2;
        sb->data = realloc(sb->data, sb->cap);
    }
    memcpy(sb->data + sb->len, s, n + 1);
    sb->len += n;
}

static void sb_printf(strbuf_t *sb, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    sb_puts(sb, tmp);
}

static void sb_free(strbuf_t *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

/* Serialize a parsed json_t node back to JSON text (round-trip for
 * packages we are not touching in `warp publish`). */
static void json_serialize_to(json_t *node, strbuf_t *sb, int indent) {
    if (!node) { sb_puts(sb, "null"); return; }
    char pad[64] = "";
    for (int i = 0; i < indent && i < 60; i++) pad[i] = ' ';
    pad[indent > 60 ? 60 : indent] = '\0';
    char pad2[64] = "";
    for (int i = 0; i < indent + 2 && i < 60; i++) pad2[i] = ' ';
    pad2[indent + 2 > 60 ? 60 : indent + 2] = '\0';

    switch (node->type) {
        case JSON_NULL:
            sb_puts(sb, "null");
            break;
        case JSON_BOOL:
            sb_puts(sb, node->v.b ? "true" : "false");
            break;
        case JSON_NUMBER:
            if (node->v.n == (double)(long long)node->v.n)
                sb_printf(sb, "%lld", (long long)node->v.n);
            else
                sb_printf(sb, "%g", node->v.n);
            break;
        case JSON_STRING: {
            char esc[4096];
            json_escape_to(node->v.s ? node->v.s : "", esc, sizeof(esc));
            sb_printf(sb, "\"%s\"", esc);
            break;
        }
        case JSON_ARRAY:
            if (node->v.arr.count == 0) { sb_puts(sb, "[]"); break; }
            sb_puts(sb, "[");
            for (int i = 0; i < node->v.arr.count; i++) {
                if (i > 0) sb_puts(sb, ",");
                sb_printf(sb, "\n%s", pad2);
                json_serialize_to(node->v.arr.items[i], sb, indent + 2);
            }
            sb_printf(sb, "\n%s]", pad);
            break;
        case JSON_OBJECT:
            if (node->v.arr.count == 0) { sb_puts(sb, "{}"); break; }
            sb_puts(sb, "{");
            for (int i = 0; i < node->v.arr.count; i++) {
                json_t *item = node->v.arr.items[i];
                if (i > 0) sb_puts(sb, ",");
                sb_printf(sb, "\n%s\"%s\": ", pad2, item->key ? item->key : "");
                json_serialize_to(item, sb, indent + 2);
            }
            sb_printf(sb, "\n%s}", pad);
            break;
    }
}

/* ── repo.conf: simple key=value file ────────────────────────── */

#define REPO_CONF_MAX_LINE 512

typedef struct {
    char name[WARP_REPO_NAME];
    char pubkey[65];            /* 64 hex + NUL: the key clients pin */
    char key[1200];             /* path to the private key that signs index.json */
    char url[WARP_MAX_URL];     /* base URL for packages */
    int  expires_days;
    /* Split keys (0.4.16): the pinned key is the offline root key and signs only
     * keys.json, while `key` is the index key that signs index.json. */
    int  split_keys;
    char root_pubkey[65];
    char index_pubkey[65];
    char online_pubkey[65];     /* optional: node and tracker metadata */
} repo_conf_t;

static void repo_conf_defaults(repo_conf_t *c) {
    memset(c, 0, sizeof(*c));
    c->expires_days = 90;
}

/* Read <dir>/repo.conf into `c`. Returns WARP_OK if the file exists. */
static int repo_conf_load(const char *dir, repo_conf_t *c) {
    char path[600];
    snprintf(path, sizeof(path), "%s/repo.conf", dir);
    size_t len = 0;
    char *text = read_file(path, &len);
    if (!text) return WARP_ERR_NOENT;
    repo_conf_defaults(c);
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line, *val = eq + 1;
        if      (strcmp(key, "name") == 0)          snprintf(c->name, sizeof(c->name), "%s", val);
        else if (strcmp(key, "pubkey") == 0)        snprintf(c->pubkey, sizeof(c->pubkey), "%s", val);
        else if (strcmp(key, "key") == 0)           snprintf(c->key, sizeof(c->key), "%s", val);
        else if (strcmp(key, "url") == 0)           snprintf(c->url, sizeof(c->url), "%s", val);
        else if (strcmp(key, "expires_days") == 0)  c->expires_days = atoi(val);
        else if (strcmp(key, "split_keys") == 0)    c->split_keys = atoi(val) != 0;
        else if (strcmp(key, "root_pubkey") == 0)   snprintf(c->root_pubkey, sizeof(c->root_pubkey), "%s", val);
        else if (strcmp(key, "index_pubkey") == 0)  snprintf(c->index_pubkey, sizeof(c->index_pubkey), "%s", val);
        else if (strcmp(key, "online_pubkey") == 0) snprintf(c->online_pubkey, sizeof(c->online_pubkey), "%s", val);
    }
    free(text);
    return WARP_OK;
}

/* Write <dir>/repo.conf: the single-key fields, plus the split-key ones once
 * the root key lives offline. */
static int repo_conf_write(const char *dir, const repo_conf_t *c) {
    char path[600];
    snprintf(path, sizeof(path), "%s/repo.conf", dir);
    FILE *f = fopen(path, "w");
    if (!f) return WARP_ERR_IO;
    fprintf(f, "name=%s\n", c->name);
    fprintf(f, "pubkey=%s\n", c->pubkey);
    fprintf(f, "key=%s\n", c->key);
    if (c->url[0]) fprintf(f, "url=%s\n", c->url);
    fprintf(f, "expires_days=%d\n", c->expires_days);
    if (c->split_keys) {
        fprintf(f, "split_keys=1\n");
        fprintf(f, "root_pubkey=%s\n", c->root_pubkey);
        fprintf(f, "index_pubkey=%s\n", c->index_pubkey);
        if (c->online_pubkey[0]) fprintf(f, "online_pubkey=%s\n", c->online_pubkey);
    }
    fclose(f);
    return WARP_OK;
}

/* `warp keygen` prints a C array meant for crypto.c; the repository commands
 * only want the files. Portably silence it (musl declares stdout as an array
 * that may not be assigned, so the descriptor is redirected instead). */
static int keygen_quiet(const char *priv_path, const char *pub_path) {
    fflush(stdout);
    int saved_fd = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (saved_fd >= 0 && devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        close(devnull);
    } else if (devnull >= 0) {
        close(devnull);
    }
    int rc = warp_keygen(priv_path, pub_path);
    fflush(stdout);
    if (saved_fd >= 0) {
        dup2(saved_fd, STDOUT_FILENO);
        close(saved_fd);
    }
    return rc;
}

/* Write `data` through a temporary file, so a crash never leaves half a
 * document where a signed one is expected. */
static int write_text_atomic(const char *path, const char *data) {
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) return WARP_ERR_IO;
    size_t len = strlen(data);
    int rc = fwrite(data, 1, len, f) == len ? WARP_OK : WARP_ERR_IO;
    if (fclose(f) != 0) rc = WARP_ERR_IO;
    if (rc == WARP_OK && rename(tmp, path) != 0) rc = WARP_ERR_IO;
    if (rc != WARP_OK) remove(tmp);
    return rc;
}

/* Sign `path` with `priv` and write the detached signature to `sig_path`. */
static int sign_file_to(const char *path, const char *priv, const char *sig_path) {
    char sig_b64[128];
    if (warp_sign_file(path, priv, sig_b64) != WARP_OK) return WARP_ERR_SIG;
    FILE *f = fopen(sig_path, "w");
    if (!f) return WARP_ERR_IO;
    fprintf(f, "%s\n", sig_b64);
    fclose(f);
    return WARP_OK;
}

/* Print a public key as 64 hex characters. */
static void pubkey_hex(const uint8_t pub[32], char out[65]) {
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", pub[i]);
    out[64] = '\0';
}

/* keys.json, signed by the offline root key: which index key may sign
 * index.json, until when, and at which keys_version. */
static void keys_json_build(strbuf_t *sb, long long keys_version, long long expires,
                            const char *index_hex, const char *online_hex) {
    sb_puts(sb, "{\n");
    sb_printf(sb, "  \"schema\": 1,\n");
    sb_printf(sb, "  \"keys_version\": %lld,\n", keys_version);
    sb_printf(sb, "  \"expires\": %lld,\n", expires);
    sb_puts(sb, "  \"index_pubkey\": \"");
    sb_puts(sb, index_hex);
    sb_puts(sb, "\"");
    if (online_hex && *online_hex) {
        sb_puts(sb, ",\n  \"online_pubkey\": \"");
        sb_puts(sb, online_hex);
        sb_puts(sb, "\"");
    }
    sb_puts(sb, "\n}\n");
}

/* ── warp repo init <dir> [options] ──────────────────────────── */

static int cmd_repo_init(int argc, char **argv) {
    if (argc < 1) {
        warp_err("Usage: warp repo init <dir> [--name <n>] [--key <priv>] [--url <base>] [--expires-days <N>]");
        warp_err("                       [--split-keys]");
        return 1;
    }
    const char *dir = argv[0];
    const char *name = NULL, *key_path = NULL, *url = NULL;
    int expires_days = 90, split_keys = 0;

    for (int i = 1; i < argc; i++) {
        if      (strcmp(argv[i], "--name") == 0 && i + 1 < argc)         name = argv[++i];
        else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc)          key_path = argv[++i];
        else if (strcmp(argv[i], "--url") == 0 && i + 1 < argc)          url = argv[++i];
        else if (strcmp(argv[i], "--expires-days") == 0 && i + 1 < argc) expires_days = atoi(argv[++i]);
        else if (strcmp(argv[i], "--split-keys") == 0)                   split_keys = 1;
        else { warp_err("Unknown option: %s", argv[i]); return 1; }
    }
    if (expires_days <= 0) expires_days = 90;
    if (split_keys && key_path) {
        warp_err("--split-keys generates its own keys; drop --key");
        return 1;
    }

    /* Default name: basename of the directory, or "custom". */
    char defname[WARP_REPO_NAME] = "custom";
    if (!name) {
        const char *base = strrchr(dir, '/');
        base = base ? base + 1 : dir;
        if (*base && strlen(base) < sizeof(defname)) {
            snprintf(defname, sizeof(defname), "%s", base);
            /* strip a trailing slash leftover */
            size_t dl = strlen(defname);
            while (dl > 0 && defname[dl-1] == '/') defname[--dl] = '\0';
        }
        if (!defname[0]) snprintf(defname, sizeof(defname), "custom");
        name = defname;
    }
    if (!repo_name_ok(name)) { warp_err("Repository name must be [a-z0-9_-]"); return 1; }

    /* Create the directory layout. */
    char packages_dir[600], deltas_dir[600], keys_dir[600], conf_path[600];
    char index_path[600], sig_path[600];
    char keys_json_path[600], keys_sig_path[600];
    snprintf(packages_dir,   sizeof(packages_dir),   "%s/packages", dir);
    snprintf(deltas_dir,     sizeof(deltas_dir),     "%s/deltas",   dir);
    snprintf(keys_dir,       sizeof(keys_dir),       "%s/keys",     dir);
    snprintf(conf_path,      sizeof(conf_path),      "%s/repo.conf", dir);
    snprintf(index_path,     sizeof(index_path),     "%s/index.json", dir);
    snprintf(sig_path,       sizeof(sig_path),       "%s/index.json.sig", dir);
    snprintf(keys_json_path, sizeof(keys_json_path), "%s/keys.json", dir);
    snprintf(keys_sig_path,  sizeof(keys_sig_path),  "%s/keys.json.sig", dir);

    if (mkdirs(packages_dir, 0755) != WARP_OK) { warp_err("Cannot create %s", packages_dir); return 1; }
    if (mkdirs(deltas_dir,   0755) != WARP_OK) { warp_err("Cannot create %s", deltas_dir);   return 1; }

    /* Keys. Single key (the default): one pair at <dir>/keys/repo.key whose
     * public half clients pin. Split keys: the root key (offline, pinned by
     * clients) signs only keys.json, the index key signs index.json, the online
     * key is for node and tracker metadata. `priv_path` is always the key that
     * signs the index, so `warp publish` never needs root.key. */
    char priv_path[1200], pub_path[1200];
    uint8_t pub[32];
    char pub_hex[65] = "";
    char root_hex[65] = "", index_hex[65] = "", online_hex[65] = "";
    repo_conf_t conf;
    repo_conf_defaults(&conf);
    snprintf(conf.name, sizeof(conf.name), "%s", name);
    conf.expires_days = expires_days;
    if (url && *url) snprintf(conf.url, sizeof(conf.url), "%s", url);

    if (split_keys) {
        static const char *kn[3] = { "root", "index", "online" };
        char kpriv[3][1200], kpub[3][1200];
        if (mkdirs(keys_dir, 0755) != WARP_OK) { warp_err("Cannot create %s", keys_dir); return 1; }
        for (int i = 0; i < 3; i++) {
            snprintf(kpriv[i], sizeof(kpriv[i]), "%s/%s.key", keys_dir, kn[i]);
            snprintf(kpub[i],  sizeof(kpub[i]),  "%s/%s.pub", keys_dir, kn[i]);
            if (path_exists(kpriv[i])) {
                warp_err("%s already exists — refusing to overwrite keys", kpriv[i]);
                return 1;
            }
            if (keygen_quiet(kpriv[i], kpub[i]) != WARP_OK) { warp_err("Key generation failed"); return 1; }
        }
        uint8_t kp[3][32];
        char kp_hex[3][65];
        for (int i = 0; i < 3; i++) {
            if (warp_pubkey_of(kpriv[i], kp[i]) != WARP_OK) { warp_err("Cannot derive public key"); return 1; }
            pubkey_hex(kp[i], kp_hex[i]);
        }
        snprintf(root_hex,   sizeof(root_hex),   "%s", kp_hex[0]);
        snprintf(index_hex,  sizeof(index_hex),  "%s", kp_hex[1]);
        snprintf(online_hex, sizeof(online_hex), "%s", kp_hex[2]);
        snprintf(priv_path, sizeof(priv_path), "%s", kpriv[1]);
        snprintf(pub_path,  sizeof(pub_path),  "%s", kpub[1]);
        snprintf(pub_hex,   sizeof(pub_hex),   "%s", root_hex);
        conf.split_keys = 1;
        snprintf(conf.pubkey,        sizeof(conf.pubkey),        "%s", root_hex);
        snprintf(conf.root_pubkey,   sizeof(conf.root_pubkey),   "%s", root_hex);
        snprintf(conf.index_pubkey,  sizeof(conf.index_pubkey),  "%s", index_hex);
        snprintf(conf.online_pubkey, sizeof(conf.online_pubkey), "%s", online_hex);
        snprintf(conf.key,           sizeof(conf.key),           "%s", priv_path);

        /* The delegation document, good for a year and signed by the root key
         * alone: the root key itself never comes near index.json. */
        strbuf_t kj; sb_init(&kj);
        keys_json_build(&kj, 1, (long long)time(NULL) + 365LL * 86400, index_hex, online_hex);
        int krc = write_text_atomic(keys_json_path, kj.data ? kj.data : "");
        sb_free(&kj);
        if (krc != WARP_OK) { warp_err("Cannot write %s", keys_json_path); return 1; }
        if (sign_file_to(keys_json_path, kpriv[0], keys_sig_path) != WARP_OK) {
            warp_err("Signing keys.json failed (root key at %s?)", kpriv[0]);
            return 1;
        }
    } else if (key_path) {
        snprintf(priv_path, sizeof(priv_path), "%s", key_path);
        if (warp_pubkey_of(priv_path, pub) != WARP_OK) {
            warp_err("Cannot read a 32-byte hex private key from %s", priv_path);
            return 1;
        }
        snprintf(pub_path, sizeof(pub_path), "%s", "");
        pubkey_hex(pub, pub_hex);
        snprintf(conf.pubkey, sizeof(conf.pubkey), "%s", pub_hex);
        snprintf(conf.key,    sizeof(conf.key),    "%s", priv_path);
    } else {
        if (mkdirs(keys_dir, 0755) != WARP_OK) { warp_err("Cannot create %s", keys_dir); return 1; }
        snprintf(priv_path, sizeof(priv_path), "%s/repo.key", keys_dir);
        snprintf(pub_path,  sizeof(pub_path),  "%s/repo.pub", keys_dir);
        if (path_exists(priv_path)) {
            warp_err("%s already exists — refusing to overwrite keys", priv_path);
            return 1;
        }
        if (keygen_quiet(priv_path, pub_path) != WARP_OK) { warp_err("Key generation failed"); return 1; }
        if (warp_pubkey_of(priv_path, pub) != WARP_OK) { warp_err("Cannot derive public key"); return 1; }
        pubkey_hex(pub, pub_hex);
        snprintf(conf.pubkey, sizeof(conf.pubkey), "%s", pub_hex);
        snprintf(conf.key,    sizeof(conf.key),    "%s", priv_path);
    }

    /* repo.conf */
    if (repo_conf_write(dir, &conf) != WARP_OK) { warp_err("Cannot write %s", conf_path); return 1; }

    /* Initial signed index.json: schema fields the client reads. */
    time_t now = time(NULL);
    long long expires = (long long)now + (long long)expires_days * 86400;
    char date_buf[32];
    struct tm *tm_utc = gmtime(&now);
    strftime(date_buf, sizeof(date_buf), "%Y-%m-%d", tm_utc);

    strbuf_t sb; sb_init(&sb);
    sb_puts(&sb, "{\n");
    sb_printf(&sb, "  \"timestamp\": \"%s\",\n", date_buf);
    sb_printf(&sb, "  \"index_version\": 1,\n");
    sb_printf(&sb, "  \"expires\": %lld,\n", expires);
    sb_puts(&sb, "  \"packages\": {}\n");
    sb_puts(&sb, "}\n");

    /* Write atomically: temp file + rename. */
    char tmp_path[640];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", index_path, (int)getpid());
    FILE *idx = fopen(tmp_path, "w");
    if (!idx) { warp_err("Cannot write %s", tmp_path); sb_free(&sb); return 1; }
    fwrite(sb.data, 1, sb.len, idx);
    fclose(idx);
    sb_free(&sb);
    if (rename(tmp_path, index_path) != 0) {
        warp_err("Cannot rename %s to %s", tmp_path, index_path);
        remove(tmp_path);
        return 1;
    }

    /* Sign the index. */
    char sig_b64[128];
    if (warp_sign_file(index_path, priv_path, sig_b64) != WARP_OK) {
        warp_err("Signing failed (private key at %s?)", priv_path);
        return 1;
    }
    FILE *sf = fopen(sig_path, "w");
    if (!sf) { warp_err("Cannot write %s", sig_path); return 1; }
    fprintf(sf, "%s\n", sig_b64);
    fclose(sf);

    /* Summary. */
    printf("\n");
    warp_ok("Repository initialized at %s", dir);
    printf("  Name:       %s\n", name);
    printf("  Public key: %s\n", pub_hex);
    printf("  Private key: %s\n", priv_path);
    if (url && *url) printf("  URL base:   %s\n", url);
    printf("  Expires:    %d days\n", expires_days);
    if (split_keys) {
        printf("  Split keys: root (offline), index, online\n");
        printf("    root.pub   %s\n", root_hex);
        printf("    index.pub  %s   (signs index.json)\n", index_hex);
        printf("    online.pub %s   (node and tracker metadata)\n", online_hex);
        printf("    keys.json  %s  + .sig, signed by root.key\n", keys_json_path);
        printf("\n");
        printf("  Keep %s/keys/root.key offline: `warp publish` signs with\n", dir);
        printf("  index.key and never needs the root key.\n");
        printf("  Replace a leaked index key with:\n");
        printf("    warp repo rotate-index-key %s --root-key <path to root.key>\n", dir);
    }
    printf("\n");
    printf("  Publish packages with:\n");
    printf("    warp publish <archive.warp> --repo %s\n", dir);
    printf("\n");
    printf("  Clients add this repository with:\n");
    printf("    warp repo add %s <url> --pubkey %s\n\n", name, pub_hex);
    return 0;
}

/* ── warp repo rotate-index-key <dir> --root-key <path> ──────── */

/* Replace the index key without bringing the root key online: the root key
 * signs a new keys.json (keys_version + 1) naming the fresh index key, and the
 * existing index.json is re-signed with that key. Everything the old index key
 * signed becomes worthless, which is what a leaked key needs. */
static int cmd_repo_rotate_index_key(int argc, char **argv) {
    if (argc < 1) {
        warp_err("Usage: warp repo rotate-index-key <dir> --root-key <root.key> [--expires-days <N>]");
        return 1;
    }
    const char *dir = argv[0], *root_key = NULL;
    int expires_days = 365;
    for (int i = 1; i < argc; i++) {
        if      (strcmp(argv[i], "--root-key") == 0 && i + 1 < argc)     root_key = argv[++i];
        else if (strcmp(argv[i], "--expires-days") == 0 && i + 1 < argc) expires_days = atoi(argv[++i]);
        else { warp_err("Unknown option: %s", argv[i]); return 1; }
    }
    if (!root_key) {
        warp_err("--root-key <path> is required: only the offline root key may name a new index key");
        return 1;
    }
    if (expires_days <= 0) expires_days = 365;

    repo_conf_t conf;
    if (repo_conf_load(dir, &conf) != WARP_OK) {
        warp_err("%s is not an initialized repository (no repo.conf)", dir);
        return 1;
    }
    if (!conf.split_keys || !conf.root_pubkey[0]) {
        warp_err("%s has a single key: there is no index key to rotate", dir);
        warp_err("A split-key repository is created with: warp repo init <dir> --split-keys");
        return 1;
    }

    /* Only the key clients pin may bless an index key. */
    uint8_t root_pub[32];
    char given[65];
    if (warp_pubkey_of(root_key, root_pub) != WARP_OK) {
        warp_err("Cannot read a 32-byte hex private key from %s", root_key);
        return 1;
    }
    pubkey_hex(root_pub, given);
    if (strcmp(given, conf.root_pubkey) != 0) {
        warp_err("%s is not this repository's root key", root_key);
        printf("  repo.conf root_pubkey: %s\n", conf.root_pubkey);
        printf("  the key given:         %s\n", given);
        return 1;
    }

    char keys_json_path[600], keys_sig_path[600], index_path[600], index_sig_path[600];
    char idx_priv[1200], idx_pub_path[1200];
    snprintf(keys_json_path, sizeof(keys_json_path), "%s/keys.json", dir);
    snprintf(keys_sig_path,  sizeof(keys_sig_path),  "%s/keys.json.sig", dir);
    snprintf(index_path,     sizeof(index_path),     "%s/index.json", dir);
    snprintf(index_sig_path, sizeof(index_sig_path), "%s/index.json.sig", dir);
    snprintf(idx_priv,       sizeof(idx_priv),       "%s/keys/index.key", dir);
    snprintf(idx_pub_path,   sizeof(idx_pub_path),   "%s/keys/index.pub", dir);

    if (!path_exists(index_path)) {
        warp_err("%s has no index.json to re-sign", dir);
        return 1;
    }

    /* The document being replaced must be the current, root-signed one: the
     * new keys_version is derived from it, and a stale file would let the
     * number go backwards or bless a key the root never approved. */
    long long prev_version = 0;
    char online_hex[65] = "";
    {
        size_t n = 0;
        char *ktext = read_file(keys_json_path, &n);
        char *ksig  = ktext ? read_file(keys_sig_path, &n) : NULL;
        if (!ktext || !ksig) {
            warp_err("%s has no keys.json + keys.json.sig — refusing to rotate", dir);
            free(ktext);
            free(ksig);
            return 1;
        }
        size_t sl = strlen(ksig);
        while (sl > 0 && (ksig[sl-1] == '\n' || ksig[sl-1] == '\r' || ksig[sl-1] == ' '))
            ksig[--sl] = '\0';
        if (warp_verify_sig_with_key(ktext, ksig, root_pub) != WARP_OK) {
            warp_err("%s/keys.json is not signed by %s — refusing to rotate", dir, root_key);
            free(ktext);
            free(ksig);
            return 1;
        }
        json_t *root = json_parse(ktext);
        json_t *kv = root ? json_get(root, "keys_version") : NULL;
        if (kv && kv->type == JSON_NUMBER) prev_version = (long long)kv->v.n;
        if (root) snprintf(online_hex, sizeof(online_hex), "%s", json_str(root, "online_pubkey", ""));
        json_free(root);
        free(ktext);
        free(ksig);
    }
    if (prev_version <= 0) {
        warp_err("%s/keys.json carries no keys_version — refusing to rotate", dir);
        return 1;
    }
    char old_index_hex[65];
    snprintf(old_index_hex, sizeof(old_index_hex), "%s", conf.index_pubkey);

    /* A fresh index key; the old one is gone, which is the point. */
    if (keygen_quiet(idx_priv, idx_pub_path) != WARP_OK) {
        warp_err("Key generation failed (%s)", idx_priv);
        return 1;
    }
    uint8_t idx_pub[32];
    char idx_hex[65];
    if (warp_pubkey_of(idx_priv, idx_pub) != WARP_OK) {
        warp_err("Cannot derive the new public key");
        return 1;
    }
    pubkey_hex(idx_pub, idx_hex);

    /* The new delegation document, signed by the offline root key. The old
     * signature goes first: a crash between the writes must never leave a new
     * keys.json beside the previous keys.json.sig. */
    long long version = prev_version + 1;
    long long expires = (long long)time(NULL) + (long long)expires_days * 86400;
    strbuf_t kj; sb_init(&kj);
    keys_json_build(&kj, version, expires, idx_hex,
                    online_hex[0] ? online_hex : conf.online_pubkey);
    int rc = write_text_atomic(keys_json_path, kj.data ? kj.data : "");
    sb_free(&kj);
    if (rc != WARP_OK) { warp_err("Cannot write %s", keys_json_path); return 1; }
    remove(keys_sig_path);
    if (sign_file_to(keys_json_path, root_key, keys_sig_path) != WARP_OK) {
        warp_err("Signing keys.json with %s failed", root_key);
        return 1;
    }

    /* repo.conf: `warp publish` keeps signing with index.key, never root.key. */
    snprintf(conf.index_pubkey, sizeof(conf.index_pubkey), "%s", idx_hex);
    snprintf(conf.key,          sizeof(conf.key),          "%s", idx_priv);
    if (!conf.online_pubkey[0] && online_hex[0])
        snprintf(conf.online_pubkey, sizeof(conf.online_pubkey), "%s", online_hex);
    if (repo_conf_write(dir, &conf) != WARP_OK) {
        warp_err("Cannot write %s/repo.conf", dir);
        return 1;
    }

    /* The index keeps its version and content: only the signer changes. */
    if (sign_file_to(index_path, idx_priv, index_sig_path) != WARP_OK) {
        warp_err("Re-signing %s with %s failed", index_path, idx_priv);
        return 1;
    }

    printf("\n");
    warp_ok("Index key rotated in %s", dir);
    printf("  keys_version: %lld -> %lld\n", prev_version, version);
    printf("  Old index key: %s\n", old_index_hex[0] ? old_index_hex : "(not recorded)");
    printf("  New index key: %s\n", idx_hex);
    printf("  keys.json expires: %lld (%d days)\n", expires, expires_days);
    printf("  index.json re-signed with %s\n", idx_priv);
    printf("\n");
    printf("  Publish the new keys.json, keys.json.sig and index.json.sig together:\n");
    printf("  the old index key is worthless from now on.\n\n");
    return 0;
}

/* ── warp publish <archive.warp> --repo <dir> [options] ──────── */

/* Convert an archive tag (x86_64, android_aarch64, macos_aarch64, ...)
 * to a platform string (linux-x86_64, android-aarch64, macos-aarch64). */
static void tag_to_platform(const char *tag, char *out, size_t cap) {
    static const char *oses[] = { "k1k", "android", "macos", "freebsd", "openbsd", "netbsd", "windows", NULL };
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", tag);
    char libc[16] = "";
    /* strip a libc suffix: _musl, _static */
    char *us = strrchr(buf, '_');
    if (us && (strcmp(us + 1, "musl") == 0 || strcmp(us + 1, "static") == 0)) {
        snprintf(libc, sizeof(libc), "-%s", us + 1);
        *us = '\0';
    }
    if (strcmp(buf, "noarch") == 0) { snprintf(out, cap, "any"); return; }
    for (int i = 0; oses[i]; i++) {
        size_t ol = strlen(oses[i]);
        if (strncmp(buf, oses[i], ol) == 0 && buf[ol] == '_') {
            snprintf(out, cap, "%s-%s%s", oses[i], buf + ol + 1, libc);
            return;
        }
    }
    snprintf(out, cap, "linux-%.30s%.10s", buf, libc);
}

/* Extract manifest.json from a .warp archive into a temp file.
 * Returns a malloc'd string with the manifest text, or NULL. */
static char *extract_manifest(const char *archive_path) {
    char tmp[600];
    snprintf(tmp, sizeof(tmp), WARP_TMP_DIR "/warp-publish-manifest-%d.json", (int)getpid());
    char cmd[1400];
    int is_zstd = warp_is_zstd(archive_path);
    if (is_zstd == -1) { remove(tmp); return NULL; }
    if (is_zstd == 1) {
        if (system("command -v zstd >/dev/null 2>&1") != 0) {
            warp_err("zstd archive but 'zstd' command not found in PATH");
            remove(tmp);
            return NULL;
        }
        snprintf(cmd, sizeof(cmd), "zstd -dc '%s' | tar -xf - -O manifest.json > '%s' 2>/dev/null", archive_path, tmp);
    } else {
        snprintf(cmd, sizeof(cmd), "tar -xzf '%s' -O manifest.json > '%s' 2>/dev/null", archive_path, tmp);
    }
    if (system(cmd) != 0) { remove(tmp); return NULL; }
    size_t len = 0;
    char *data = read_file(tmp, &len);
    remove(tmp);
    return data;
}

/* Read a config value (key or url or expires_days) from repo.conf,
 * falling back to defaults. Helper for cmd_publish. */
static void publish_load_conf(const char *repo_dir, repo_conf_t *conf) {
    repo_conf_defaults(conf);
    repo_conf_load(repo_dir, conf);
}

int cmd_publish(int argc, char **argv) {
    if (argc < 1) {
        warp_err("Usage: warp publish <archive.warp> --repo <dir> [--key <priv>] [--url-base <url>]");
        warp_err("          [--notes <text>|--notes-file <path>] [--expires-days <N>]");
        return 1;
    }
    const char *archive = argv[0];
    const char *repo_dir = NULL, *key_opt = NULL, *url_base_opt = NULL;
    const char *notes = NULL, *notes_file = NULL;
    int expires_days_opt = -1;

    for (int i = 1; i < argc; i++) {
        if      (strcmp(argv[i], "--repo") == 0 && i + 1 < argc)          repo_dir = argv[++i];
        else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc)           key_opt = argv[++i];
        else if (strcmp(argv[i], "--url-base") == 0 && i + 1 < argc)      url_base_opt = argv[++i];
        else if (strcmp(argv[i], "--notes") == 0 && i + 1 < argc)         notes = argv[++i];
        else if (strcmp(argv[i], "--notes-file") == 0 && i + 1 < argc)    notes_file = argv[++i];
        else if (strcmp(argv[i], "--expires-days") == 0 && i + 1 < argc)  expires_days_opt = atoi(argv[++i]);
        else { warp_err("Unknown option: %s", argv[i]); return 1; }
    }

    if (!repo_dir) { warp_err("--repo <dir> is required"); return 1; }
    if (!path_exists(archive)) { warp_err("Archive not found: %s", archive); return 1; }

    /* The directory must be an initialized repository. */
    char conf_path[600];
    snprintf(conf_path, sizeof(conf_path), "%s/repo.conf", repo_dir);
    if (!path_exists(conf_path)) {
        warp_err("%s is not an initialized repository (no repo.conf)", repo_dir);
        warp_err("Run: warp repo init %s", repo_dir);
        return 1;
    }

    repo_conf_t conf;
    publish_load_conf(repo_dir, &conf);

    /* Resolve the signing key. */
    char priv_path[1200];
    if (key_opt) {
        snprintf(priv_path, sizeof(priv_path), "%s", key_opt);
    } else if (conf.key[0]) {
        snprintf(priv_path, sizeof(priv_path), "%s", conf.key);
    } else {
        snprintf(priv_path, sizeof(priv_path), "%s/keys/repo.key", repo_dir);
    }
    if (!path_exists(priv_path)) {
        warp_err("Private key not found: %s", priv_path);
        return 1;
    }

    /* Resolve release notes. */
    char notes_buf[1024] = "";
    if (notes_file) {
        size_t nlen = 0;
        char *ntext = read_file(notes_file, &nlen);
        if (!ntext) { warp_err("Cannot read notes file: %s", notes_file); return 1; }
        /* strip trailing newlines */
        size_t nl = strlen(ntext);
        while (nl > 0 && (ntext[nl-1] == '\n' || ntext[nl-1] == '\r')) ntext[--nl] = '\0';
        snprintf(notes_buf, sizeof(notes_buf), "%s", ntext);
        free(ntext);
        notes = notes_buf;
    }

    /* Extract and parse the manifest from the archive. */
    char *manifest_text = extract_manifest(archive);
    if (!manifest_text) {
        warp_err("Cannot extract manifest.json from %s (not a valid .warp archive?)", archive);
        return 1;
    }
    json_t *manifest = json_parse(manifest_text);
    free(manifest_text);
    if (!manifest) { warp_err("Invalid manifest.json in %s", archive); return 1; }

    char pkg_name[WARP_MAX_NAME] = "", pkg_ver[WARP_MAX_NAME] = "";
    char pkg_desc[256] = "";
    char pkg_license[128] = "";
    snprintf(pkg_name, sizeof(pkg_name), "%s", json_str(manifest, "name", ""));
    snprintf(pkg_ver,  sizeof(pkg_ver),  "%s", json_str(manifest, "version", ""));
    snprintf(pkg_desc, sizeof(pkg_desc), "%s", json_str(manifest, "description", ""));
    snprintf(pkg_license, sizeof(pkg_license), "%s", json_str(manifest, "license", ""));

    /* Platform: from the filename <name>-<ver>-<tag>.warp, else the
     * manifest, else this machine's platform. */
    char platform[48] = "";
    const char *base = strrchr(archive, '/');
    base = base ? base + 1 : archive;
    char fname[512];
    snprintf(fname, sizeof(fname), "%s", base);
    /* strip .warp */
    char *dot = strstr(fname, ".warp");
    if (dot) *dot = '\0';
    /* fname is now <name>-<ver>-<tag>; the tag is after the last '-' */
    char *last_dash = strrchr(fname, '-');
    if (last_dash && last_dash[1]) {
        tag_to_platform(last_dash + 1, platform, sizeof(platform));
    }
    if (!platform[0]) {
        const char *mplat = json_str(manifest, "platform", "");
        if (mplat && *mplat) snprintf(platform, sizeof(platform), "%s", mplat);
    }
    if (!platform[0]) snprintf(platform, sizeof(platform), "%s", warp_platform());

    if (!pkg_name[0] || !pkg_ver[0]) {
        warp_err("manifest.json in %s has no name or version", archive);
        json_free(manifest);
        return 1;
    }

    /* deps from the manifest, normalised like make-index.py does. */
    json_t *deps = json_get(manifest, "deps");

    /* Compute sha256 and size of the archive. */
    char sha256[WARP_SHA256_HEX];
    if (warp_sha256_file(archive, sha256) != WARP_OK) {
        warp_err("Cannot hash %s", archive);
        json_free(manifest);
        return 1;
    }
    long archive_size = file_size(archive);

    /* Copy the archive into the repository. */
    char packages_dir[600], dest_path[1200];
    snprintf(packages_dir, sizeof(packages_dir), "%s/packages", repo_dir);
    if (mkdirs(packages_dir, 0755) != WARP_OK) {
        warp_err("Cannot create %s", packages_dir);
        json_free(manifest);
        return 1;
    }
    snprintf(dest_path, sizeof(dest_path), "%s/%s", packages_dir, base);
    if (copy_file(archive, dest_path) != WARP_OK) {
        warp_err("Cannot copy %s to %s", archive, dest_path);
        json_free(manifest);
        return 1;
    }

    /* Package URL: --url-base (as-is), else url= from repo.conf (the repo
     * root; packages live under packages/), else a relative path. */
    char pkg_url[WARP_MAX_URL * 2];
    if (url_base_opt && *url_base_opt) {
        snprintf(pkg_url, sizeof(pkg_url), "%.500s/%.500s", url_base_opt, base);
    } else if (conf.url[0]) {
        snprintf(pkg_url, sizeof(pkg_url), "%.400s/packages/%.500s", conf.url, base);
    } else {
        snprintf(pkg_url, sizeof(pkg_url), "packages/%.500s", base);
    }

    /* Read the existing index.json. */
    char index_path[600], sig_path[600];
    snprintf(index_path, sizeof(index_path), "%s/index.json", repo_dir);
    snprintf(sig_path,   sizeof(sig_path),   "%s/index.json.sig", repo_dir);

    long long prev_version = 0;
    json_t *old_root = NULL;
    if (path_exists(index_path)) {
        size_t ilen = 0;
        char *itext = read_file(index_path, &ilen);
        if (itext) {
            old_root = json_parse(itext);
            free(itext);
            if (old_root) {
                json_t *iv = json_get(old_root, "index_version");
                if (iv && iv->type == JSON_NUMBER) prev_version = (long long)iv->v.n;
            }
        }
    }
    long long new_version = prev_version + 1;
    if (new_version < 1) new_version = 1;

    int expires_days = expires_days_opt > 0 ? expires_days_opt
                     : conf.expires_days > 0 ? conf.expires_days : 90;
    time_t now = time(NULL);
    long long expires = (long long)now + (long long)expires_days * 86400;
    char date_buf[32];
    struct tm *tm_utc = gmtime(&now);
    strftime(date_buf, sizeof(date_buf), "%Y-%m-%d", tm_utc);

    /* Build the new index.json. */
    strbuf_t sb; sb_init(&sb);
    sb_puts(&sb, "{\n");
    sb_printf(&sb, "  \"timestamp\": \"%s\",\n", date_buf);
    sb_printf(&sb, "  \"index_version\": %lld,\n", new_version);
    sb_printf(&sb, "  \"expires\": %lld,\n", expires);
    sb_puts(&sb, "  \"packages\": {");

    /* Iterate existing packages, replacing/adding ours. */
    json_t *old_pkgs = old_root ? json_get(old_root, "packages") : NULL;
    int first = 1;
    int wrote_ours = 0;

    if (old_pkgs && old_pkgs->type == JSON_OBJECT) {
        for (int i = 0; i < old_pkgs->v.arr.count; i++) {
            json_t *pkg = old_pkgs->v.arr.items[i];
            if (!pkg || !pkg->key) continue;
            if (strcmp(pkg->key, pkg_name) == 0) continue;  /* replaced below */
            if (!first) sb_puts(&sb, ",");
            sb_printf(&sb, "\n    \"%s\": ", pkg->key);
            json_serialize_to(pkg, &sb, 4);
            first = 0;
        }
    }

    /* Now write our package entry. */
    if (!first) sb_puts(&sb, ",");
    sb_printf(&sb, "\n    \"%s\": {\n", pkg_name);
    sb_printf(&sb, "      \"version\": \"%s\",\n", pkg_ver);
    if (pkg_desc[0]) {
        char esc[512];
        json_escape_to(pkg_desc, esc, sizeof(esc));
        sb_printf(&sb, "      \"description\": \"%s\",\n", esc);
    }
    if (notes && *notes) {
        char esc[2048];
        json_escape_to(notes, esc, sizeof(esc));
        sb_printf(&sb, "      \"release_notes\": \"%s\",\n", esc);
    }
    if (pkg_license[0]) {
        char esc[256];
        json_escape_to(pkg_license, esc, sizeof(esc));
        sb_printf(&sb, "      \"license\": \"%s\",\n", esc);
    }
    /* deps from the manifest */
    if (deps && deps->type == JSON_ARRAY && deps->v.arr.count > 0) {
        sb_puts(&sb, "      \"deps\": [");
        for (int d = 0; d < deps->v.arr.count; d++) {
            json_t *dep = deps->v.arr.items[d];
            if (d > 0) sb_puts(&sb, ", ");
            if (dep->type == JSON_STRING) {
                char esc[256];
                json_escape_to(dep->v.s, esc, sizeof(esc));
                sb_printf(&sb, "\"%s\"", esc);
            } else if (dep->type == JSON_OBJECT) {
                json_serialize_to(dep, &sb, 6);
            }
        }
        sb_puts(&sb, "],\n");
    }
    /* Top-level fields mirror the primary build for older clients. */
    sb_printf(&sb, "      \"sha256\": \"%s\",\n", sha256);
    sb_printf(&sb, "      \"size\": %ld,\n", archive_size);
    {
        char esc[WARP_MAX_URL * 2 + 8];
        json_escape_to(pkg_url, esc, sizeof(esc));
        sb_printf(&sb, "      \"url\": \"%s\",\n", esc);
    }
    /* builds map keyed by platform */
    sb_printf(&sb, "      \"builds\": {\n");
    sb_printf(&sb, "        \"%s\": {\n", platform);
    sb_printf(&sb, "          \"version\": \"%s\",\n", pkg_ver);
    sb_printf(&sb, "          \"sha256\": \"%s\",\n", sha256);
    sb_printf(&sb, "          \"size\": %ld,\n", archive_size);
    {
        char esc[WARP_MAX_URL * 2 + 8];
        json_escape_to(pkg_url, esc, sizeof(esc));
        sb_printf(&sb, "          \"url\": \"%s\"\n", esc);
    }
    sb_puts(&sb, "        }\n");
    sb_puts(&sb, "      }\n");
    sb_puts(&sb, "    }\n");
    wrote_ours = 1;
    (void)wrote_ours;

    sb_puts(&sb, "  }\n");
    sb_puts(&sb, "}\n");

    if (old_root) json_free(old_root);
    json_free(manifest);

    /* Write atomically. */
    char tmp_path[640];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", index_path, (int)getpid());
    FILE *idx = fopen(tmp_path, "w");
    if (!idx) { warp_err("Cannot write %s", tmp_path); sb_free(&sb); return 1; }
    fwrite(sb.data, 1, sb.len, idx);
    fclose(idx);
    sb_free(&sb);
    if (rename(tmp_path, index_path) != 0) {
        warp_err("Cannot rename %s to %s", tmp_path, index_path);
        remove(tmp_path);
        return 1;
    }

    /* Sign. */
    char sig_b64[128];
    if (warp_sign_file(index_path, priv_path, sig_b64) != WARP_OK) {
        warp_err("Signing failed (private key at %s?)", priv_path);
        return 1;
    }
    FILE *sf = fopen(sig_path, "w");
    if (!sf) { warp_err("Cannot write %s", sig_path); return 1; }
    fprintf(sf, "%s\n", sig_b64);
    fclose(sf);

    /* Confirmation. */
    printf("\n");
    warp_ok("Published %s %s [%s]", pkg_name, pkg_ver, platform);
    printf("  SHA256:       %s\n", sha256);
    printf("  Size:         %ld bytes\n", archive_size);
    printf("  URL:          %s\n", pkg_url);
    printf("  index_version: %lld -> %lld\n", prev_version, new_version);
    printf("  Expires:      %lld (%d days)\n", expires, expires_days);
    if (notes && *notes)
        printf("  Release notes: attached\n");
    printf("\n");
    return 0;
}
