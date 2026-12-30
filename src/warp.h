#ifndef WARP_H
#define WARP_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

/* ── version & paths ─────────────────────────────────────────── */
#define WARP_VERSION     "0.4.18"
/* Where things live. Linux: /var/lib/warp and /usr/local/bin (root). macOS: a prefix owned by the
 * user, /opt/warp (like Homebrew's), so nothing is installed by root afterwards and `warp shellenv`
 * puts /opt/warp/bin on the PATH. Termux: under $PREFIX, there is no root and no /tmp there. */
/* WARP_STORE_DIR, WARP_BIN_DIR and WARP_SYSROOT are the defaults of a build (the tests override them
 * with -D); at run time `--root DIR` (or WARP_ROOT) moves everything under DIR, see target.c. */
#if defined(__ANDROID__)
#define WARP_PREFIX      "/data/data/com.termux/files/usr"
#ifndef WARP_STORE_DIR
#define WARP_STORE_DIR   WARP_PREFIX "/var/lib/warp"
#endif
#ifndef WARP_BIN_DIR
#define WARP_BIN_DIR     WARP_PREFIX "/bin"
#endif
#define WARP_TMP_DIR     WARP_PREFIX "/tmp"
#elif defined(__APPLE__)
#ifndef WARP_STORE_DIR
#define WARP_STORE_DIR   "/opt/warp"
#endif
#ifndef WARP_BIN_DIR
#define WARP_BIN_DIR     WARP_STORE_DIR "/bin"
#endif
#define WARP_TMP_DIR     "/tmp"
#else
#ifndef WARP_STORE_DIR
#define WARP_STORE_DIR   "/var/lib/warp"
#endif
#ifndef WARP_BIN_DIR
#define WARP_BIN_DIR     "/usr/local/bin"
#endif
#define WARP_TMP_DIR     "/tmp"
#endif
#ifndef WARP_SYSROOT
#define WARP_SYSROOT     ""
#endif
/* The target: where `install` puts things (a root directory, "" = this system) and which platform
 * it takes builds for. By default both are this machine; `warp --root DIR --platform k1k-x86_64
 * install ...` stages packages for another system, K1K services for the /SVC of a disk image. */
extern char g_warp_root[512];
const char *warp_sysroot(void);                /* where system links and /SVC go: --root, else the build default */
const char *warp_store(void);                  /* <root><store dir> */
const char *warp_bin(void);                    /* <root><bin dir> */
const char *warp_store_at(const char *suffix); /* <root><store dir><suffix>, valid until 8 more calls */
int         warp_set_root(const char *dir);
int         warp_set_platform(const char *platform);   /* "<os>-<arch>"; NULL clears */
const char *warp_target_os(void);
const char *warp_target_arch(void);
int         warp_target_is_host(void);
#define WARP_INDEX_MIRRORS 3
extern const char *g_warp_mirrors[WARP_INDEX_MIRRORS];
/* The machine this binary was built for. WARP installs prebuilt packages only:
 * the client takes the build made for its own OS and architecture from the
 * index and never compiles anything. The pair is the "platform", written
 * `<os>-<arch>` (linux-x86_64, linux-aarch64, android-aarch64, macos-aarch64). */
#ifndef WARP_ARCH
#  if defined(__x86_64__)
#    define WARP_ARCH    "x86_64"
#  elif defined(__aarch64__)
#    define WARP_ARCH    "aarch64"
#  elif defined(__riscv) && __riscv_xlen == 64
#    define WARP_ARCH    "riscv64"
#  else
#    error "Unknown architecture: build with -DWARP_ARCH=\"<arch>\""
#  endif
#endif
#ifndef WARP_OS
#  if defined(__ANDROID__)
#    define WARP_OS      "android"       /* Termux: bionic, not glibc */
#  elif defined(__k1k__)
#    define WARP_OS      "k1k"           /* warp running on K1K itself */
#  elif defined(__linux__)
#    define WARP_OS      "linux"
#  elif defined(__APPLE__)
#    define WARP_OS      "macos"
#  else
#    error "Unknown OS: build with -DWARP_OS=\"<os>\""
#  endif
#endif
#define WARP_PLATFORM    WARP_OS "-" WARP_ARCH
const char *warp_archive_tag(void);
/* The machine's C library ("glibc", "musl", "bionic", "" on macOS) and the platforms whose
 * builds it can run, best first. warp_platform() is the first of them. */
const char *warp_libc(void);
int         warp_platform_candidates(const char **out, int max);
const char *warp_platform(void);
const char *warp_ui_lang(void);        /* "ru", "de", ... from WARP_LANG/LANGUAGE/LC_ALL/LC_MESSAGES/LANG; "en" by default */   /* archive name part: "x86_64" on Linux, "android_aarch64" elsewhere */

/* ── P2P / seeding ───────────────────────────────────────────── */
#define WARP_PEER_PORT       7777
#define WARP_PEERS_CACHE     warp_store_at("/peers.json")
#define WARP_PEERS_MAX       64
#define WARP_PEER_URL_MAX    256
#define WARP_PEERS_MAX_AGE   300   /* peer list TTL: 5 minutes */
#define WARP_P2P_TIMEOUT     30L   /* per-peer download timeout (seconds) */
#define WARP_P2P_MAX_TRIES   5     /* max peers to try before fallback */
#ifndef WARP_TRACKER_URL
#define WARP_TRACKER_URL     "https://keytron-prime.org/warp"
#endif

/* ── compile-time flags ──────────────────────────────────────── */
/* Define WARP_SKIP_SIG_VERIFY to skip Ed25519 signature checks (dev) */
/* #define WARP_SKIP_SIG_VERIFY */

/* ── return codes ────────────────────────────────────────────── */
#define WARP_OK           0
#define WARP_ERR_ARGS    -1
#define WARP_ERR_IO      -2
#define WARP_ERR_NET     -3
#define WARP_ERR_HASH    -4
#define WARP_ERR_SIG     -5
#define WARP_ERR_JSON    -6
#define WARP_ERR_NOENT   -7
#define WARP_ERR_EXIST   -8
#define WARP_ERR_INVAL   -9

/* ── manifest ────────────────────────────────────────────────── */
#define WARP_MAX_DEPS    32
#define WARP_MAX_BINS    64
#define WARP_MAX_NAME    128
#define WARP_MAX_URL     512
#define WARP_SHA256_HEX  65   /* 64 hex chars + NUL */

#define WARP_MAX_COMPONENTS 16
/* One optional part of a package (manifest "components"): its name, the
 * path prefixes inside files/ it covers (space separated) and whether it is
 * unpacked unless the user says --without. */
typedef struct {
    char   name[WARP_MAX_NAME];
    char   paths[512];
    int    def;
} warp_component_t;

typedef struct {
    char   name[WARP_MAX_NAME];
    char   version[WARP_MAX_NAME];
    char   arch[32];
    char   description[256];
    char   developer[WARP_MAX_NAME];
    char   files_sha256[WARP_SHA256_HEX];
    char   signature[128];           /* base64 Ed25519 sig */
    char   deps[WARP_MAX_DEPS][WARP_MAX_NAME];
    int    deps_count;
    char   install_bins[WARP_MAX_BINS][WARP_MAX_NAME];
    int    bins_count;
    /* "components": optional parts of the package. Each names a few path
     * prefixes inside files/; a part that is not wanted is never unpacked. */
    warp_component_t components[WARP_MAX_COMPONENTS];
    int    comp_count;
} warp_manifest_t;

/* ── repositories ────────────────────────────────────────────── */
#define WARP_DEFAULT_REPO "k1os"
#define WARP_REPOS_CONF   warp_store_at("/repos.json")
#define WARP_REPOS_DIR    warp_store_at("/repos")
#define WARP_MAX_REPOS    16
#define WARP_MAX_MIRRORS  4
#define WARP_REPO_NAME    64

typedef struct {
    char    name[WARP_REPO_NAME];
    char    mirrors[WARP_MAX_MIRRORS][WARP_MAX_URL];
    int     mirror_count;
    uint8_t pubkey[32];       /* Ed25519 key that must sign this repo's index */
    int     enabled;
    int     builtin;          /* the compiled-in k1os repository */
    char    peer_list_url[WARP_MAX_URL];  /* from this repo's signed index; empty = no P2P */
} warp_repo_t;

/* ── index entry ─────────────────────────────────────────────── */
#define WARP_MAX_DELTAS  8
#define WARP_MAX_ENTRY_DEPS 16

/* A delta that rebuilds this version's archive from an older one. */
typedef struct {
    char   from_version[WARP_MAX_NAME];
    char   from_sha256[WARP_SHA256_HEX];   /* sha256 of the old archive */
    char   url[WARP_MAX_URL];
    char   sha256[WARP_SHA256_HEX];        /* sha256 of the delta file */
    size_t size;
} warp_delta_ref_t;

/* A dependency pinned by the signed index — never taken from the archive. */
typedef struct {
    char   name[WARP_MAX_NAME];
    char   version[WARP_MAX_NAME];
    char   repo[WARP_REPO_NAME];           /* "" = same repository */
} warp_dep_ref_t;

typedef struct {
    char   name[WARP_MAX_NAME];
    char   version[WARP_MAX_NAME];
    char   description[256];
    char   license[128];       /* what the publisher states in the index (SPDX or a name), "" = not stated */
    char   sha256[WARP_SHA256_HEX];
    char   url[WARP_MAX_URL];
    size_t size;
    char   repo[WARP_REPO_NAME];
    warp_delta_ref_t deltas[WARP_MAX_DELTAS];
    int    delta_count;
    warp_dep_ref_t   deps[WARP_MAX_ENTRY_DEPS];
    int    dep_count;
    char   platform[48];        /* the build chosen for this machine (e.g. linux-x86_64-static) */
    int    no_build;            /* 1 = the index has no build for this platform */
    int    versioned;           /* 1 = listed as name@version (an older release), not the latest */
    char   available[160];      /* platforms that do have one (for the message) */
    char   release_notes[1024]; /* optional release notes for this version (0.4.14) */
} warp_pkg_entry_t;

typedef struct {
    warp_pkg_entry_t *entries;
    int               count;
    int               capacity;
    char              timestamp[32];
    char              signature[128];
    warp_repo_t       repos[WARP_MAX_REPOS];        /* repositories consulted */
    int               repo_count;
    int               refresh_failed;               /* enabled repos whose refresh failed */
} warp_index_t;

/* ── P2P peer ────────────────────────────────────────────────── */
typedef struct {
    char url[WARP_PEER_URL_MAX];  /* e.g. http://1.2.3.4:7777 */
} warp_peer_t;

typedef struct {
    warp_peer_t peers[WARP_PEERS_MAX];
    int         count;
} warp_peer_list_t;

/* ── volunteer seeding config ────────────────────────────────── */
#define WARP_SEED_CONF     warp_store_at("/seed.conf")
#define WARP_VOLUNTEER_DIR warp_store_at("/volunteer")

typedef struct {
    size_t quota_bytes;          /* disk limit for volunteer cache          */
    int    serve;                /* 1=serve to peers, 0=cache-only          */
    size_t monthly_limit_bytes;  /* max upload per calendar month (0=∞)     */
    size_t monthly_used_bytes;   /* bytes uploaded this month               */
    char   month_tag[8];         /* "YYYY-MM" – reset sentinel              */
    int    cheap_sd;             /* 1=cheap SD card mode (cache in /tmp)   */
    /* ── 0.4.2 ── */
    int    volunteer;            /* 1=volunteer mode: also cache rarely seeded packages */
    int    unlimited;            /* 1=no size limit, take every package     */
    size_t max_packages;         /* max packages in volunteer cache (0=∞)   */
    size_t reserve_bytes;        /* disk space to keep free (0=default 1G)  */
    unsigned long long uploaded_total;   /* bytes sent over the whole life  */
    unsigned long long served_total;     /* packages sent over the whole life */
    int    stats_consent;        /* 1=user agreed to send anonymous counters */
    int    consent_asked;        /* 1=the question has been asked already   */
    int    port;                 /* port the node listens on and announces; 0 = WARP_PEER_PORT */
    int    consent_schema;       /* which report the consent covers (see WARP_REPORT_SCHEMA) */
    char   node_id[33];          /* random anonymous node id (hex)          */
} warp_seed_config_t;

/* The anonymous report grows now and then; a consent given for an older, smaller
 * one does not cover the new fields until the user has seen and accepted them. */
#define WARP_REPORT_SCHEMA   3
#define WARP_RESERVE_DEFAULT ((size_t)1073741824)   /* keep 1 GiB free */
#define WARP_NODE_PID        warp_store_at("/node.pid")
#define WARP_NET_STATS_CACHE warp_store_at("/net-stats.json")

extern char g_volunteer_dir[512];
/* warp install --with / --without: space separated component names, for the
 * next install_entry() of this process (cmd_install sets them). */
extern char g_install_with[256];
extern char g_install_without[256];
/* warp install --with / --without: space separated component names, for the
 * next install_entry() of this process (cmd_install sets them). */
extern char g_install_with[256];
extern char g_install_without[256];
/* warp install --with / --without: space separated component names, for the
 * next install_entry() of this process (cmd_install sets them). */
extern char g_install_with[256];
extern char g_install_without[256];

/* ── installed package info ──────────────────────────────────── */
typedef struct {
    char name[WARP_MAX_NAME];
    char version[WARP_MAX_NAME];
    char hash12[13];    /* first 12 chars of sha256 */
    char store_path[512];
} warp_installed_t;

/* ── crypto.h (inline) ───────────────────────────────────────── */
/* SHA-256 (sha256.c): streaming, no dependencies */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n; } warp_sha256_t;
void warp_sha256_init  (warp_sha256_t *c);
void warp_sha256_update(warp_sha256_t *c, const void *data, size_t len);
void warp_sha256_final (warp_sha256_t *c, uint8_t out[32]);
int  warp_sha256_file(const char *path, char out_hex[WARP_SHA256_HEX]);
int  warp_sha256_buf(const uint8_t *buf, size_t len, char out_hex[WARP_SHA256_HEX]);
const char *warp_ca_bundle(void);       /* root certificates, or NULL for libcurl's default */
int  warp_keygen(const char *privkey_path, const char *pubkey_path);
int  warp_pubkey_of(const char *privkey_hex_path, uint8_t pub[32]);
int  warp_random(void *buf, size_t len);
int  warp_verify_index_sig(const char *data, const char *sig_b64);
int  warp_verify_sig_with_key(const char *data, const char *sig_b64, const uint8_t pubkey[32]);
int  warp_ed25519_verify(const uint8_t *msg, size_t msg_len,
                          const uint8_t sig[64],
                          const uint8_t pubkey[32]);
int  warp_sign_buf(const uint8_t *msg, size_t msg_len,
                    const uint8_t *privkey, size_t privkey_len,
                    uint8_t sig[64]);
int  warp_sign_file(const char *path, const char *privkey_hex_path, char out_b64[128]);
int  warp_base64_decode(const char *in, uint8_t *out, size_t *out_len);
int  warp_base64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap);
int  warp_hex_decode(const char *in, uint8_t *out, size_t out_cap, size_t *out_len);

/* ── json.h (inline) ─────────────────────────────────────────── */
typedef enum { JSON_NULL, JSON_BOOL, JSON_NUMBER, JSON_STRING,
               JSON_ARRAY, JSON_OBJECT } json_type_t;

typedef struct json_t {
    json_type_t       type;
    char             *key;       /* set when inside object */
    union {
        int           b;         /* JSON_BOOL  */
        double        n;         /* JSON_NUMBER*/
        char         *s;         /* JSON_STRING*/
        struct {
            struct json_t **items;
            int             count;
        } arr;                   /* JSON_ARRAY + JSON_OBJECT */
    } v;
} json_t;

json_t *json_parse(const char *src);
json_t *json_get(json_t *obj, const char *key);
const char *json_str(json_t *node, const char *key, const char *def);
double      json_num(json_t *node, const char *key, double def);
void        json_free(json_t *node);

/* ── download.h (inline) ─────────────────────────────────────── */
typedef struct {
    int   show_progress;
    int   connect_timeout;   /* seconds to establish the connection; 0 = 15 */
    int   stall_timeout;     /* abort after this many seconds below 1 KB/s; 0 = 30 */
    char  computed_sha256[WARP_SHA256_HEX];   /* filled after download */
} warp_dl_opts_t;

int   warp_download(const char *url, const char *dest_path, warp_dl_opts_t *opts);
/* Try `url` as published, then the same file name on each of the repository's mirrors. */
int   warp_download_pkg(const char *url, const warp_repo_t *repo, const char *dest_path, warp_dl_opts_t *opts);
char *warp_download_str(const char *url);

/* ── repo.h (inline) ─────────────────────────────────────────── */
int  repos_load(warp_repo_t *out, int *count);
int  repos_save(const warp_repo_t *repos, int count);
const warp_repo_t *repos_find(const warp_repo_t *repos, int count, const char *name);
void repo_cache_dir(const warp_repo_t *r, char *out, size_t cap);

/* ── delta.h (inline) ────────────────────────────────────────── */
int  delta_make(const char *old_path, const char *new_path, const char *out_path);
int  delta_apply(const char *old_path, const char *delta_path, const char *out_path,
                 const char *expected_new_sha, char out_sha[WARP_SHA256_HEX]);

/* ── store.h (inline) ────────────────────────────────────────── */
int  store_init(void);
int  store_add_ex(const warp_manifest_t *m, const char *warp_path, const char *sha256,
                  const char *disabled_components);
/* .warp-components of a stored version: the parts that were left out (" " separated). */
int  store_components_disabled(const char *store_pkg, char *out, size_t sz);
/* "cuda (off), docs (on)" for warp info; WARP_ERR_INVAL when the package has no components. */
int  store_components_report(const char *store_pkg, char *out, size_t sz);
int  store_add(const warp_manifest_t *m, const char *warp_path, const char *sha256);
int  store_activate(const char *name, const char *hash12);
int  store_remove(const char *name);
int  store_rollback(const char *name);
int  store_list(warp_installed_t **out, int *count);
int  store_is_installed(const char *name, warp_installed_t *info);

/* ── versions side by side (store.c, versions.c) ─────────────── */
typedef struct {
    char hash12[13];
    char version[WARP_MAX_NAME];
    char path[512];
    int  active;
} warp_version_t;
int  store_name_ok(const char *name);
int  store_split_dir(const char *dirname, char *name, size_t nsz, char *hash12);
int  store_versions(const char *name, warp_version_t **out, int *count);
int  store_switch(const char *name, const char *spec);
int  store_history(const char *name, char (*out)[13], int max);
int  store_pin_get(const char *name, char *ver, size_t sz);
int  store_pin_set(const char *name, const char *ver);
void store_pin_clear(const char *name);
void store_free_list(warp_installed_t *list, int count);

/* system links and triggers (links.c) */
unsigned links_clear(const char *name);
unsigned links_apply(const char *name, const char *store_pkg, int *failed);
void     links_run_triggers(unsigned mask);

/* reverse dependencies (deps.c) */
typedef struct {
    char pkg[WARP_MAX_NAME];           /* the active package that depends */
    char pkg_version[WARP_MAX_NAME];
    char wants[WARP_MAX_NAME];         /* the exact version it needs, "" = any */
} warp_dependent_t;
void store_write_deps(const char *name, const char *hash12, const warp_pkg_entry_t *e);
int  store_dependents(const char *name, const char *except, warp_dependent_t *out, int max);
int  deps_blockers(const char *name, const char *version, const char *except, const char *what);
void deps_warn_active(const char *name);

/* system users and groups (users.c) */
int  users_apply(const char *name, const json_t *manifest);

/* ── index.h (inline) ────────────────────────────────────────── */
int  index_load(warp_index_t *idx, int force_refresh);
int  index_search(const warp_index_t *idx, const char *query,
                  warp_pkg_entry_t **results, int *count);
int  index_find(const warp_index_t *idx, const char *name,
                warp_pkg_entry_t *out);
const warp_repo_t *index_repo_of(const warp_index_t *idx, const warp_pkg_entry_t *e);
void index_free(warp_index_t *idx);

/* ── p2p.h (inline) ──────────────────────────────────────────── */
int    p2p_load_peers(warp_peer_list_t *out, const char *list_url);
int    p2p_download(const char *pkg_name, const char *sha256_expected,
                    const char *dest_path, warp_peer_list_t *peers);
int    p2p_announce(const char *announce_url, const char *pkg_name,
                    const char *sha256, int port, int is_volunteer);
int    p2p_node_run(warp_seed_config_t *cfg, int port);
int    node_port(void);                 /* the saved --port, else WARP_PEER_PORT */
int    p2p_node_signal(int sig);
int    seed_config_load(warp_seed_config_t *cfg);
int    seed_config_save(const warp_seed_config_t *cfg);
size_t volunteer_used_bytes(void);
size_t volunteer_count(void);
size_t warp_parse_size(const char *s);
void   warp_fmt_size(size_t bytes, char *buf, size_t bufsz);
void   seed_config_defaults(warp_seed_config_t *cfg);

/* ── stats (stats.c) ─────────────────────────────────────────── */
void stats_ensure_node_id(warp_seed_config_t *cfg);
void stats_print_disclosure(const warp_seed_config_t *cfg);
int  stats_ask_consent(warp_seed_config_t *cfg);     /* interactive Y/N, default N */
int  stats_report(const warp_seed_config_t *cfg);    /* POST counters, only with consent */
int  stats_fetch_network(void);                      /* GET tracker /status into cache */
void stats_print_local(const warp_seed_config_t *cfg);
void stats_print_network(void);
void stats_print_help_line(void);                    /* offline, for warp --help */

/* ── commands ────────────────────────────────────────────────── */
int cmd_install   (int argc, char **argv);
int cmd_remove    (int argc, char **argv);
int cmd_list      (int argc, char **argv);
int cmd_search    (int argc, char **argv);
int cmd_rollback  (int argc, char **argv);
int cmd_info      (int argc, char **argv);
int cmd_update    (int argc, char **argv);
int cmd_keygen    (int argc, char **argv);
int cmd_sign      (int argc, char **argv);
int cmd_verify    (int argc, char **argv);
int cmd_pubkey    (int argc, char **argv);
int cmd_sha256    (int argc, char **argv);
int cmd_pack      (int argc, char **argv);
int cmd_seed      (int argc, char **argv);
int cmd_volunteer (int argc, char **argv);
int cmd_stats     (int argc, char **argv);
int cmd_versions  (int argc, char **argv);
int cmd_license   (int argc, char **argv);
int cmd_changelog (int argc, char **argv);
int cmd_switch    (int argc, char **argv);
int cmd_pin       (int argc, char **argv);
int cmd_unpin     (int argc, char **argv);
int cmd_run       (int argc, char **argv);
int cmd_gc        (int argc, char **argv);
int cmd_links     (int argc, char **argv);
int cmd_upgrade   (int argc, char **argv);
int cmd_repo      (int argc, char **argv);
int cmd_publish   (int argc, char **argv);
int cmd_delta     (int argc, char **argv);
int cmd_delta_apply(int argc, char **argv);
int cmd_export    (int argc, char **argv);
int cmd_apply     (int argc, char **argv);
int cmd_node      (int argc, char **argv);
int cmd_probe     (int argc, char **argv);

/* ── zstd support ─────────────────────────────────────────────── */
/* Check if a .warp archive uses zstd compression (magic bytes 0x28 0xB5 0x2F 0xFD).
 * Returns 1 for zstd, 0 for gzip (or unknown), -1 on error. */
int warp_is_zstd(const char *path);

/* ── utils ───────────────────────────────────────────────────── */
#define WARP_RED    "\033[0;31m"
#define WARP_GREEN  "\033[0;32m"
#define WARP_YELLOW "\033[1;33m"
#define WARP_CYAN   "\033[0;36m"
#define WARP_BOLD   "\033[1m"
#define WARP_RESET  "\033[0m"

#define warp_ok(fmt, ...)  fprintf(stdout, WARP_GREEN  "  ✓ " WARP_RESET fmt "\n", ##__VA_ARGS__)
#define warp_err(fmt, ...) fprintf(stderr, WARP_RED    "  ✗ " WARP_RESET fmt "\n", ##__VA_ARGS__)
#define warp_info(fmt,...) fprintf(stdout, WARP_CYAN   "  → " WARP_RESET fmt "\n", ##__VA_ARGS__)
#define warp_warn(fmt,...) fprintf(stdout, WARP_YELLOW "  ! " WARP_RESET fmt "\n", ##__VA_ARGS__)

int  mkdirs(const char *path, mode_t mode);
int  path_exists(const char *path);
int  copy_file(const char *src, const char *dst);
long file_size(const char *path);
char *read_file(const char *path, size_t *len);

#endif /* WARP_H */
