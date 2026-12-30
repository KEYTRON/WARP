/* Package index: one signed index.json per repository, merged in repository
 * order. Only an index whose detached signature verifies with that
 * repository's key is ever cached or trusted. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include "warp.h"

#define INDEX_MAX_AGE 3600   /* refresh if older than 1 hour */

static void cache_paths(const warp_repo_t *r, char *idx, size_t idx_cap, char *sig, size_t sig_cap) {
    char dir[512];
    repo_cache_dir(r, dir, sizeof(dir));
    snprintf(idx, idx_cap, "%s/index.json", dir);
    snprintf(sig, sig_cap, "%s/index.json.sig", dir);
}

static int is_stale(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 1;
    return (time(NULL) - st.st_mtime) > INDEX_MAX_AGE;
}

static void trim_sig(char *sig) {
    size_t n = strlen(sig);
    while (n > 0 && (sig[n-1] == '\n' || sig[n-1] == '\r' || sig[n-1] == ' '))
        sig[--n] = '\0';
}

static int write_file(const char *path, const char *data) {
    FILE *f = fopen(path, "w");
    if (!f) return WARP_ERR_IO;
    fwrite(data, 1, strlen(data), f);
    fclose(f);
    return WARP_OK;
}

/* ── rollback protection (0.4.13) ───────────────────────────────
 * A signed index may carry two top-level numbers, both covered by the
 * Ed25519 signature: `index_version` (monotonic per repository) and
 * `expires` (Unix timestamp, UTC). An index older than the one already
 * seen, or past its expiry, is refused even though it verifies. An index
 * without these fields (every repository published before 0.4.13) is
 * accepted as before. */
static long long json_i64(json_t *root, const char *key) {
    json_t *v = json_get(root, key);
    if (!v || v->type != JSON_NUMBER) return 0;
    return (long long)v->v.n;          /* double holds 53 bits: any Unix timestamp fits */
}

static void version_path(const warp_repo_t *r, char *out, size_t cap) {
    char dir[512];
    repo_cache_dir(r, dir, sizeof(dir));
    snprintf(out, cap, "%s/index_version", dir);
}

static long long last_seen_version(const warp_repo_t *r) {
    char path[600];
    version_path(r, path, sizeof(path));
    size_t len;
    char *s = read_file(path, &len);
    if (!s) return 0;
    long long v = strtoll(s, NULL, 10);
    free(s);
    return v > 0 ? v : 0;
}

static void store_version(const warp_repo_t *r, long long v) {
    char path[600], buf[32];
    version_path(r, path, sizeof(path));
    snprintf(buf, sizeof(buf), "%lld\n", v);
    write_file(path, buf);
}

/* Is this (already signature-verified) index fresh enough to be trusted? */
static int check_freshness(const warp_repo_t *r, const char *data, long long *version_out) {
    if (version_out) *version_out = 0;
    json_t *root = json_parse(data);
    if (!root || root->type != JSON_OBJECT) { json_free(root); return WARP_OK; }  /* parse_repo reports it */
    long long expires = json_i64(root, "expires");
    long long version = json_i64(root, "index_version");
    json_free(root);

    if (expires > 0) {
        time_t now = time(NULL);
        /* Only a sane clock (2020-01-01 or later) can judge an expiry date. */
        if (now > 1577836800 && (long long)now > expires) {
            warp_err("[%s] index expired (expires %lld, now %lld) — refusing it",
                     r->name, expires, (long long)now);
            return WARP_ERR_SIG;
        }
    }
    if (version > 0) {
        long long last = last_seen_version(r);
        if (version < last) {
            warp_err("[%s] index rollback refused: version %lld < last seen %lld",
                     r->name, version, last);
            return WARP_ERR_SIG;
        }
    }
    if (version_out) *version_out = version;
    return WARP_OK;
}

/* ── split keys (0.4.16) ────────────────────────────────────────
 * A repository may keep its root key offline. The key the client pins
 * (`repo->pubkey`) then signs only `keys.json`, a small document that names
 * the key allowed to sign `index.json` (and an optional online key for node
 * and tracker metadata). Verifying an index therefore has two paths:
 *
 *   1. the pinned key signed the index itself — every repository published
 *      before 0.4.16, and still the fast path;
 *   2. the pinned key signed `keys.json` and `keys.json` names the index key.
 *
 * Both signatures are checked, `keys.json` must not be expired and its
 * `keys_version` must never go back, so a stolen index key is replaced with a
 * new `keys.json` without ever bringing the root key online. The verified
 * `keys_version` and the delegation document are cached next to the index,
 * exactly like `index_version`. */

/* The split-key fields of <repo>/keys.json, after both checks pass. */
typedef struct {
    uint8_t   index_pub[32];
    uint8_t   online_pub[32];
    int       has_online;
    long long keys_version;
    long long expires;
} warp_keys_doc_t;

static void keys_cache_paths(const warp_repo_t *r, char *json, size_t json_cap,
                             char *sig, size_t sig_cap, char *version, size_t ver_cap) {
    char dir[512];
    repo_cache_dir(r, dir, sizeof(dir));
    if (json && json_cap) snprintf(json, json_cap, "%s/keys.json", dir);
    if (sig && sig_cap)   snprintf(sig, sig_cap, "%s/keys.json.sig", dir);
    if (version && ver_cap) snprintf(version, ver_cap, "%s/keys_version", dir);
}

static long long last_seen_keys_version(const warp_repo_t *r) {
    char path[600];
    keys_cache_paths(r, NULL, 0, NULL, 0, path, sizeof(path));
    size_t len;
    char *s = read_file(path, &len);
    if (!s) return 0;
    long long v = strtoll(s, NULL, 10);
    free(s);
    return v > 0 ? v : 0;
}

static void store_keys_version(const warp_repo_t *r, long long v) {
    char path[600], buf[32];
    keys_cache_paths(r, NULL, 0, NULL, 0, path, sizeof(path));
    snprintf(buf, sizeof(buf), "%lld\n", v);
    write_file(path, buf);
}

/* Is this (already signature-verified) keys.json usable? Refuses an unknown
 * schema, an expired document, a missing or rolled-back keys_version and an
 * index key that is not a 32-byte Ed25519 public key. */
static int keys_doc_check(const warp_repo_t *r, const char *data, warp_keys_doc_t *out) {
    memset(out, 0, sizeof(*out));
    json_t *root = json_parse(data);
    if (!root || root->type != JSON_OBJECT) {
        json_free(root);
        warp_err("[%s] keys.json is not a JSON object — refusing it", r->name);
        return WARP_ERR_JSON;
    }
    long long schema   = json_i64(root, "schema");
    long long expires  = json_i64(root, "expires");
    long long version  = json_i64(root, "keys_version");
    char index_hex[WARP_SHA256_HEX] = "", online_hex[WARP_SHA256_HEX] = "";
    snprintf(index_hex,  sizeof(index_hex),  "%s", json_str(root, "index_pubkey",  ""));
    snprintf(online_hex, sizeof(online_hex), "%s", json_str(root, "online_pubkey", ""));
    json_free(root);

    if (schema != 1) {
        warp_err("[%s] keys.json schema %lld is not supported (this warp knows schema 1) — refusing it",
                 r->name, schema);
        return WARP_ERR_SIG;
    }
    if (expires > 0) {
        time_t now = time(NULL);
        if (now > 1577836800 && (long long)now > expires) {
            warp_err("[%s] keys.json expired (expires %lld, now %lld) — refusing it",
                     r->name, expires, (long long)now);
            return WARP_ERR_SIG;
        }
    } else {
        warp_err("[%s] keys.json has no expiry date — refusing it", r->name);
        return WARP_ERR_SIG;
    }
    if (version <= 0) {
        warp_err("[%s] keys.json carries no keys_version — refusing it", r->name);
        return WARP_ERR_SIG;
    }
    long long last = last_seen_keys_version(r);
    if (version < last) {
        warp_err("[%s] key rollback refused: keys_version %lld < last seen %lld",
                 r->name, version, last);
        return WARP_ERR_SIG;
    }
    size_t klen = 0;
    if (warp_hex_decode(index_hex, out->index_pub, 32, &klen) != WARP_OK || klen != 32) {
        warp_err("[%s] keys.json index_pubkey is not 64 hex characters — refusing it", r->name);
        return WARP_ERR_SIG;
    }
    int zeroes = 1;
    for (int i = 0; i < 32; i++) if (out->index_pub[i]) { zeroes = 0; break; }
    if (zeroes) {
        warp_err("[%s] keys.json names a zeroed index key — refusing it", r->name);
        return WARP_ERR_SIG;
    }
    /* The online key is only recorded: nodes arrive in a later stage, and the
     * root signature already covers whatever it says. */
    if (online_hex[0] &&
        warp_hex_decode(online_hex, out->online_pub, 32, &klen) == WARP_OK && klen == 32)
        out->has_online = 1;
    out->keys_version = version;
    out->expires      = expires;
    return WARP_OK;
}

/* The chain, for one mirror: keys.json and keys.json.sig from that very
 * mirror (never mixed with another one), the document verified with the pinned
 * root key, then the index signature verified with the index key it names.
 * WARP_ERR_NOENT means the mirror publishes no delegation document at all. */
static int fetch_keys_chain(const warp_repo_t *r, int mirror,
                            const char *data, const char *sig,
                            char **keys_out, char **keys_sig_out, long long *version_out) {
    char url[WARP_MAX_URL + 32];
    *keys_out = NULL;
    *keys_sig_out = NULL;
    *version_out = 0;

    snprintf(url, sizeof(url), "%s/keys.json", r->mirrors[mirror]);
    char *kdata = warp_download_str(url);
    if (!kdata) return WARP_ERR_NOENT;
    snprintf(url, sizeof(url), "%s/keys.json.sig", r->mirrors[mirror]);
    char *ksig = warp_download_str(url);
    if (!ksig || !*ksig) { free(ksig); free(kdata); return WARP_ERR_NOENT; }
    trim_sig(ksig);

    if (warp_verify_sig_with_key(kdata, ksig, r->pubkey) != WARP_OK) {
        warp_err("[%s] Mirror %d: keys.json signature does not verify against the pinned root key — refusing it",
                 r->name, mirror + 1);
        free(ksig);
        free(kdata);
        return WARP_ERR_SIG;
    }
    warp_keys_doc_t doc;
    int rc = keys_doc_check(r, kdata, &doc);
    if (rc != WARP_OK) { free(ksig); free(kdata); return rc; }

    if (warp_verify_sig_with_key(data, sig, doc.index_pub) != WARP_OK) {
        warp_err("[%s] Mirror %d: index signature does not verify against the index key in keys.json (revoked or tampered) — refusing it",
                 r->name, mirror + 1);
        free(ksig);
        free(kdata);
        return WARP_ERR_SIG;
    }
    *keys_out     = kdata;
    *keys_sig_out = ksig;
    *version_out  = doc.keys_version;
    return WARP_OK;
}

/* The cached pair: the pinned key first, then the cached keys.json. Used when
 * an index already on disk is re-checked (`warp search` without a refresh). */
static int cached_index_ok(const warp_repo_t *r, const char *data, const char *sig) {
    if (warp_verify_sig_with_key(data, sig, r->pubkey) == WARP_OK) return WARP_OK;

    char json_path[600], sig_path[600];
    keys_cache_paths(r, json_path, sizeof(json_path), sig_path, sizeof(sig_path), NULL, 0);
    size_t n = 0;
    char *kdata = read_file(json_path, &n);
    char *ksig  = kdata ? read_file(sig_path, &n) : NULL;
    if (!kdata || !ksig) { free(kdata); free(ksig); return WARP_ERR_SIG; }
    trim_sig(ksig);

    int rc = WARP_ERR_SIG;
    if (warp_verify_sig_with_key(kdata, ksig, r->pubkey) != WARP_OK) {
        warp_err("[%s] Cached keys.json is not signed by the pinned root key — refusing the cached index", r->name);
    } else {
        warp_keys_doc_t doc;
        rc = keys_doc_check(r, kdata, &doc);
        if (rc == WARP_OK && warp_verify_sig_with_key(data, sig, doc.index_pub) != WARP_OK) {
            warp_err("[%s] Cached index is not signed by the index key in keys.json — refusing it", r->name);
            rc = WARP_ERR_SIG;
        }
    }
    free(kdata);
    free(ksig);
    return rc;
}

/* Fetch index.json and its detached index.json.sig from the same mirror
 * and verify the pair in memory before anything touches the cache. A
 * mirror that is stale, unsigned or tampered is skipped for the next
 * one; mixing an index from one mirror with a signature from another
 * can never verify and only hides which mirror is broken. */
static int fetch_and_cache(const warp_repo_t *r) {
    char url[WARP_MAX_URL + 32];
    int saw_unverified = 0;

    for (int i = 0; i < r->mirror_count; i++) {
        warp_info("[%s] Fetching index from mirror %d ...", r->name, i + 1);
        snprintf(url, sizeof(url), "%s/index.json", r->mirrors[i]);
        char *data = warp_download_str(url);
        if (!data) continue;

        snprintf(url, sizeof(url), "%s/index.json.sig", r->mirrors[i]);
        char *sig = warp_download_str(url);
        if (!sig || !*sig) {
            warp_warn("[%s] Mirror %d serves an unsigned index — skipping it", r->name, i + 1);
            free(data);
            free(sig);
            saw_unverified = 1;
            continue;
        }
        trim_sig(sig);
        /* Fast path: the pinned key signed the index itself. Only when that
         * fails is the keys.json chain tried, on this same mirror. */
        char *keys_data = NULL, *keys_sig = NULL;
        long long keys_version = 0;
        if (warp_verify_sig_with_key(data, sig, r->pubkey) != WARP_OK) {
            int krc = fetch_keys_chain(r, i, data, sig, &keys_data, &keys_sig, &keys_version);
            if (krc == WARP_ERR_NOENT) {
                warp_warn("[%s] Mirror %d: index signature does not verify (stale or tampered) and it serves no keys.json — skipping it",
                          r->name, i + 1);
            }
            if (krc != WARP_OK) {
                free(keys_data);
                free(keys_sig);
                free(data);
                free(sig);
                saw_unverified = 1;
                continue;
            }
        }

        /* Signature is good; freshness is the next gate: an expired index or one
         * older than the last seen version never reaches the cache. */
        long long version = 0;
        if (check_freshness(r, data, &version) != WARP_OK) {
            free(keys_data);
            free(keys_sig);
            free(data);
            free(sig);
            saw_unverified = 1;
            continue;
        }

        char dir[512], idx_path[600], sig_path[600];
        char keys_json_path[600], keys_sig_path[600];
        repo_cache_dir(r, dir, sizeof(dir));
        cache_paths(r, idx_path, sizeof(idx_path), sig_path, sizeof(sig_path));
        keys_cache_paths(r, keys_json_path, sizeof(keys_json_path),
                            keys_sig_path, sizeof(keys_sig_path), NULL, 0);
        if (mkdirs(dir, 0755) != WARP_OK) {
            warp_err("Failed to create %s (Permission denied?)", dir);
            free(keys_data);
            free(keys_sig);
            free(data);
            free(sig);
            return WARP_ERR_IO;
        }
        /* The delegation document lands first. A crash between the writes must
         * never leave a new index next to a keys.json that does not name its
         * signing key: the cached pair would then fail to verify and be
         * refused until the next update. Same for the index and its signature:
         * the signature is removed before the index it belongs to is replaced. */
        int rc = WARP_OK;
        if (keys_data) {
            remove(keys_sig_path);
            rc = write_file(keys_json_path, keys_data);
            if (rc == WARP_OK) rc = write_file(keys_sig_path, keys_sig);
        }
        if (rc == WARP_OK) {
            remove(sig_path);
            rc = write_file(idx_path, data);
            if (rc == WARP_OK) rc = write_file(sig_path, sig);
        }
        free(keys_data);
        free(keys_sig);
        free(data);
        free(sig);
        if (rc != WARP_OK) {
            /* Never leave a half-written pair behind. */
            remove(sig_path);
            remove(keys_sig_path);
            warp_err("Failed to write %s (Permission denied?). Run with sudo!", idx_path);
            return WARP_ERR_IO;
        }
        if (version > 0) store_version(r, version);
        if (keys_version > 0) store_keys_version(r, keys_version);
        return WARP_OK;
    }

    if (saw_unverified) {
        warp_err("[%s] No mirror served a correctly signed index", r->name);
        return WARP_ERR_SIG;
    }
    warp_err("[%s] Failed to fetch index from all mirrors", r->name);
    return WARP_ERR_NET;
}

/* Two-letter language from a value like "ru_RU.UTF-8" or "de:en"; false when empty. */
static int lang_prefix(const char *v, char out[8]) {
    size_t n = 0;
    while (n < 7 && v[n] && v[n] != '_' && v[n] != '.' && v[n] != ':' && v[n] != '@' && v[n] != '-')
        { out[n] = (char)((v[n] >= 'A' && v[n] <= 'Z') ? v[n] + 32 : v[n]); n++; }
    out[n] = '\0';
    return n > 0;
}

/* Language of the user interface, the way gettext decides it: WARP_LANG wins; the locale
 * (LC_ALL, LC_MESSAGES, LANG) says C/POSIX = English whatever else is set; otherwise the
 * LANGUAGE list, then the locale's own language. "en" when nothing is set. */
const char *warp_ui_lang(void) {
    static char lang[8];
    static int done;
    if (done) return lang;
    done = 1;
    snprintf(lang, sizeof(lang), "en");

    const char *forced = getenv("WARP_LANG");
    if (forced && lang_prefix(forced, lang)) return lang;
    snprintf(lang, sizeof(lang), "en");

    const char *loc = getenv("LC_ALL");
    if (!loc || !*loc) loc = getenv("LC_MESSAGES");
    if (!loc || !*loc) loc = getenv("LANG");
    if (loc && (strcmp(loc, "C") == 0 || strcmp(loc, "POSIX") == 0)) return lang;

    const char *list = getenv("LANGUAGE");
    if (list && lang_prefix(list, lang)) return lang;
    if (loc && lang_prefix(loc, lang)) return lang;
    snprintf(lang, sizeof(lang), "en");
    return lang;
}

/* The part of an entry that differs per build: version, archive, deltas, deps.
 * `src` is the build object (or the entry itself for a legacy index);
 * `top` supplies what a build leaves out. */
static void parse_build(json_t *src, json_t *top, warp_pkg_entry_t *e) {
    strncpy(e->version, json_str(src, "version", json_str(top, "version", "?")), WARP_MAX_NAME-1);
    strncpy(e->sha256,  json_str(src, "sha256", ""), WARP_SHA256_HEX-1);
    strncpy(e->url,     json_str(src, "url",    ""), WARP_MAX_URL-1);
    e->size = (size_t)json_num(src, "size", 0);
    /* Release notes for this version (0.4.14): on the build first, then the entry. */
    const char *notes = json_str(src, "release_notes", "");
    if (notes && *notes) strncpy(e->release_notes, notes, sizeof(e->release_notes) - 1);

    json_t *deltas = json_get(src, "deltas");
    if (deltas && deltas->type == JSON_ARRAY) {
        for (int i = 0; i < deltas->v.arr.count && e->delta_count < WARP_MAX_DELTAS; i++) {
            json_t *d = deltas->v.arr.items[i];
            if (!d || d->type != JSON_OBJECT) continue;
            warp_delta_ref_t *ref = &e->deltas[e->delta_count];
            strncpy(ref->from_version, json_str(d, "from_version", ""), WARP_MAX_NAME-1);
            strncpy(ref->from_sha256,  json_str(d, "from_sha256",  ""), WARP_SHA256_HEX-1);
            strncpy(ref->url,          json_str(d, "url",          ""), WARP_MAX_URL-1);
            strncpy(ref->sha256,       json_str(d, "sha256",       ""), WARP_SHA256_HEX-1);
            ref->size = (size_t)json_num(d, "size", 0);
            if (ref->from_sha256[0] && ref->url[0] && ref->sha256[0]) e->delta_count++;
        }
    }

    json_t *deps = json_get(src, "deps");
    if (!deps) deps = json_get(top, "deps");
    if (deps && deps->type == JSON_ARRAY) {
        for (int i = 0; i < deps->v.arr.count && e->dep_count < WARP_MAX_ENTRY_DEPS; i++) {
            json_t *d = deps->v.arr.items[i];
            if (!d) continue;
            warp_dep_ref_t *dep = &e->deps[e->dep_count];
            if (d->type == JSON_STRING) {
                strncpy(dep->name, d->v.s, WARP_MAX_NAME-1);
            } else if (d->type == JSON_OBJECT) {
                strncpy(dep->name,    json_str(d, "name",    ""), WARP_MAX_NAME-1);
                strncpy(dep->version, json_str(d, "version", ""), WARP_MAX_NAME-1);
                strncpy(dep->repo,    json_str(d, "repo",    ""), WARP_REPO_NAME-1);
            }
            if (dep->name[0]) e->dep_count++;
        }
    }
}

/* Pick the build made for this machine. Only a build for this very platform
 * (or an explicit "any" for architecture-independent packages) is used: a
 * binary for another OS or CPU is never installed, and nothing is built here. */
static void parse_entry(json_t *pkg, const warp_repo_t *r, warp_pkg_entry_t *e) {
    memset(e, 0, sizeof(*e));
    /* "name" is the latest release, "name@1.2" an older one kept for pinning. */
    const char *at = strchr(pkg->key, '@');
    size_t nl = at ? (size_t)(at - pkg->key) : strlen(pkg->key);
    if (nl >= WARP_MAX_NAME) nl = WARP_MAX_NAME - 1;
    memcpy(e->name, pkg->key, nl);
    e->versioned = at != NULL;
    strncpy(e->description, json_str(pkg, "description", ""),  sizeof(e->description)-1);
    strncpy(e->license,     json_str(pkg, "license", ""),      sizeof(e->license)-1);
    strncpy(e->repo,        r->name,                           WARP_REPO_NAME-1);
    /* Release notes at the entry level (0.4.14); a build-level one overrides in parse_build. */
    strncpy(e->release_notes, json_str(pkg, "release_notes", ""), sizeof(e->release_notes)-1);
    /* The description in the user's language, when the index has one (English is the default). */
    json_t *tr = json_get(pkg, "descriptions");
    if (tr && tr->type == JSON_OBJECT && strcmp(warp_ui_lang(), "en") != 0) {
        const char *t = json_str(tr, warp_ui_lang(), "");
        if (*t) strncpy(e->description, t, sizeof(e->description)-1);
    }

    json_t *builds = json_get(pkg, "builds");
    if (builds && builds->type == JSON_OBJECT) {
        json_t *mine = NULL;
        const char *cand[4];
        int nc = warp_platform_candidates(cand, 4);
        for (int c = 0; c < nc && !mine; c++) {
            mine = json_get(builds, cand[c]);
            if (mine && mine->type != JSON_OBJECT) mine = NULL;
            else if (mine) snprintf(e->platform, sizeof(e->platform), "%s", cand[c]);
        }
        if (!mine) {
            mine = json_get(builds, "any");
            if (mine) snprintf(e->platform, sizeof(e->platform), "any");
        }
        if (mine && mine->type == JSON_OBJECT) {
            parse_build(mine, pkg, e);
            return;
        }
        for (int i = 0; i < builds->v.arr.count; i++) {
            json_t *b = builds->v.arr.items[i];
            if (!b || !b->key) continue;
            size_t used = strlen(e->available);
            snprintf(e->available + used, sizeof(e->available) - used, "%s%s", used ? ", " : "", b->key);
        }
    } else if (strcmp(warp_platform(), "linux-x86_64") == 0) {
        snprintf(e->platform, sizeof(e->platform), "linux-x86_64");
        parse_build(pkg, pkg, e);          /* legacy index: the entry is the x86_64 build */
        return;
    } else {
        snprintf(e->available, sizeof(e->available), "linux-x86_64");
    }

    e->no_build = 1;
    strncpy(e->version, json_str(pkg, "version", "?"), WARP_MAX_NAME-1);
}

/* Parse one repository's cached index (re-verifying the cached pair) and
 * append its packages; a name already provided by an earlier repository
 * wins, so repository order is priority order. */
static int parse_repo(warp_repo_t *r, warp_index_t *idx) {
    char idx_path[600], sig_path[600];
    cache_paths(r, idx_path, sizeof(idx_path), sig_path, sizeof(sig_path));

    size_t len;
    char *data = read_file(idx_path, &len);
    if (!data) return WARP_ERR_IO;
    size_t sig_len = 0;
    char *sig = read_file(sig_path, &sig_len);
    if (sig) trim_sig(sig);
    if (!sig || !*sig || cached_index_ok(r, data, sig) != WARP_OK) {
        warp_err("[%s] Cached index has no valid signature — refusing to trust it", r->name);
        free(sig);
        free(data);
        return WARP_ERR_SIG;
    }
    free(sig);

    /* The cached index is re-checked as well: an index that expired while it
     * sat in the cache, or one older than the last version seen, is refused. */
    if (check_freshness(r, data, NULL) != WARP_OK) {
        free(data);
        return WARP_ERR_SIG;
    }

    json_t *root = json_parse(data);
    free(data);
    if (!root || root->type != JSON_OBJECT) {
        json_free(root);
        return WARP_ERR_JSON;
    }
    if (!idx->timestamp[0])
        strncpy(idx->timestamp, json_str(root, "timestamp", ""), sizeof(idx->timestamp)-1);
    strncpy(r->peer_list_url, json_str(root, "peer_list_url", ""), WARP_MAX_URL-1);

    json_t *pkgs = json_get(root, "packages");
    if (!pkgs || pkgs->type != JSON_OBJECT) {
        json_free(root);
        return WARP_ERR_JSON;
    }

    int need = idx->count + pkgs->v.arr.count;
    if (need > idx->capacity) {
        idx->capacity = need + 8;
        idx->entries = realloc(idx->entries, idx->capacity * sizeof(warp_pkg_entry_t));
    }
    for (int i = 0; i < pkgs->v.arr.count; i++) {
        json_t *pkg = pkgs->v.arr.items[i];
        if (!pkg || pkg->type != JSON_OBJECT || !pkg->key) continue;
        /* Every repository's entry is kept: a plain name resolves to the earliest repository that has a
         * build for this platform (index_find), `repo/name` reaches any of them. */
        parse_entry(pkg, r, &idx->entries[idx->count++]);
    }
    json_free(root);
    return WARP_OK;
}

int index_load(warp_index_t *idx, int force_refresh) {
    memset(idx, 0, sizeof(*idx));
    repos_load(idx->repos, &idx->repo_count);

    int loaded = 0;
    for (int i = 0; i < idx->repo_count; i++) {
        warp_repo_t *r = &idx->repos[i];
        if (!r->enabled) continue;
        char idx_path[600], sig_path[600];
        cache_paths(r, idx_path, sizeof(idx_path), sig_path, sizeof(sig_path));
        if (force_refresh || is_stale(idx_path)) {
            int rc = fetch_and_cache(r);
            if (rc != WARP_OK) {
                idx->refresh_failed++;
                if (!path_exists(idx_path)) continue;
                warp_warn("[%s] Using cached index (fetch failed)", r->name);
            }
        }
        if (parse_repo(r, idx) == WARP_OK) loaded++;
    }
    return loaded ? WARP_OK : WARP_ERR_NET;
}

/* `name`, `repo/name`, `name@version` or `repo/name@version`. A repository
 * prefix selects the entry from one repository even when an earlier one
 * publishes the same package name; a version selects that release instead of
 * the latest. */
int index_find(const warp_index_t *idx, const char *name, warp_pkg_entry_t *out) {
    const char *slash = strchr(name, '/');
    char repo[64] = "";
    if (slash) {
        size_t n = (size_t)(slash - name);
        if (n == 0 || n >= sizeof(repo) || !slash[1]) return WARP_ERR_NOENT;
        memcpy(repo, name, n);
        repo[n] = '\0';
        name = slash + 1;
    }
    char base[WARP_MAX_NAME];
    const char *ver = NULL;
    const char *at = strchr(name, '@');
    size_t bl = at ? (size_t)(at - name) : strlen(name);
    if (bl == 0 || bl >= sizeof(base)) return WARP_ERR_NOENT;
    memcpy(base, name, bl);
    base[bl] = '\0';
    if (at) {
        ver = at + 1;
        if (!*ver) return WARP_ERR_NOENT;
    }
    /* First pass: the earliest repository with a build for this machine; second: the earliest
     * match at all, so the "no build for this platform" message still has an entry to talk about. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < idx->count; i++) {
            const warp_pkg_entry_t *e = &idx->entries[i];
            if (repo[0] && strcmp(e->repo, repo) != 0) continue;
            if (strcmp(e->name, base) != 0) continue;
            if (ver ? strcmp(e->version, ver) != 0 : e->versioned) continue;
            if (pass == 0 && e->no_build) continue;
            if (out) *out = *e;
            return WARP_OK;
        }
    }
    return WARP_ERR_NOENT;
}

const warp_repo_t *index_repo_of(const warp_index_t *idx, const warp_pkg_entry_t *e) {
    const warp_repo_t *r = repos_find(idx->repos, idx->repo_count, e->repo);
    return r ? r : &idx->repos[0];
}

int index_search(const warp_index_t *idx, const char *query,
                  warp_pkg_entry_t **results, int *count) {
    *results = malloc((idx->count ? idx->count : 1) * sizeof(warp_pkg_entry_t));
    *count = 0;
    for (int i = 0; i < idx->count; i++) {
        const warp_pkg_entry_t *e = &idx->entries[i];
        if (e->versioned) continue;      /* older releases show up in `warp versions` */
        {   /* a name offered by several repositories is listed once: the one a plain install would pick */
            warp_pkg_entry_t pick;
            if (index_find(idx, e->name, &pick) == WARP_OK && strcmp(pick.repo, e->repo) != 0) continue;
        }
        if (strcasestr(e->name, query) || strcasestr(e->description, query)) {
            (*results)[(*count)++] = *e;
        }
    }
    return WARP_OK;
}

void index_free(warp_index_t *idx) {
    free(idx->entries);
    memset(idx, 0, sizeof(*idx));
}

/* Part of an archive's name after name-version-: the architecture on Linux (the
 * names that already exist), `<os>_<arch>` on any other OS. */
const char *warp_archive_tag(void) {
    static char tag[64];
    if (strcmp(warp_target_os(), "linux") == 0) snprintf(tag, sizeof(tag), "%s", warp_target_arch());
    else                                        snprintf(tag, sizeof(tag), "%s_%s", warp_target_os(), warp_target_arch());
    return tag;
}
