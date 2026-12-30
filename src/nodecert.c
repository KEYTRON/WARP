/* Node certificate generation, signing, verification, and revocation.
 *
 * WARP 0.4.18: Desk Card #135
 * "WARP 0.4.18: сертификаты узлов и отзыв (Node mode slice 1: warp node)"
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>
#include <ctype.h>
#include "warp.h"
#include "vendor/monocypher.h"
#include "vendor/monocypher-ed25519.h"

/* ── local JSON node creation (since json.c's is static) ────────── */

static json_t *node_new(json_type_t t) {
    json_t *n = calloc(1, sizeof(json_t));
    if (n) n->type = t;
    return n;
}

/* ── helpers ────────────────────────────────────────────────────── */

static int write_file_atomic(const char *path, const void *data, size_t len, mode_t mode) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) return WARP_ERR_IO;
    ssize_t w = write(fd, data, len);
    int rc = (w == (ssize_t)len) ? WARP_OK : WARP_ERR_IO;
    if (close(fd) != 0) rc = WARP_ERR_IO;
    if (rc == WARP_OK) {
        if (chmod(tmp, mode) != 0) rc = WARP_ERR_IO;
    }
    if (rc == WARP_OK) {
        if (rename(tmp, path) != 0) rc = WARP_ERR_IO;
    } else {
        unlink(tmp);
    }
    return rc;
}

static int read_pubkey_hex(const char *arg, uint8_t pub[32]) {
    /* arg is either a 64-hex string or a file path containing 64-hex */
    size_t len = strlen(arg);
    if (len == 64) {
        /* direct hex string */
        return warp_hex_decode(arg, pub, 32, NULL);
    }
    /* file path */
    size_t n = 0;
    char *hex = read_file(arg, &n);
    if (!hex) return WARP_ERR_IO;
    int rc = warp_hex_decode(hex, pub, 32, NULL);
    free(hex);
    return rc;
}

static int parse_scope(const char *scope_str, json_t **out_arr) {
    if (!scope_str || !*scope_str) {
        *out_arr = node_new(JSON_ARRAY);
        json_t *all = node_new(JSON_STRING);
        all->v.s = strdup("all");
        (*out_arr)->v.arr.items = malloc(sizeof(json_t*));
        (*out_arr)->v.arr.items[0] = all;
        (*out_arr)->v.arr.count = 1;
        return WARP_OK;
    }
    *out_arr = node_new(JSON_ARRAY);
    if (!*out_arr) return WARP_ERR_IO;
    int cap = 8;
    (*out_arr)->v.arr.items = malloc(cap * sizeof(json_t*));
    char *copy = strdup(scope_str);
    char *tok = strtok(copy, ",");
    while (tok) {
        while (*tok && isspace((unsigned char)*tok)) tok++;
        char *end = tok + strlen(tok);
        while (end > tok && isspace((unsigned char)end[-1])) end--;
        *end = '\0';
        if (*tok) {
            json_t *item = node_new(JSON_STRING);
            item->v.s = strdup(tok);
            if ((*out_arr)->v.arr.count >= cap) {
                cap *= 2;
                (*out_arr)->v.arr.items = realloc((*out_arr)->v.arr.items, cap * sizeof(json_t*));
            }
            (*out_arr)->v.arr.items[(*out_arr)->v.arr.count++] = item;
        }
        tok = strtok(NULL, ",");
    }
    free(copy);
    return WARP_OK;
}

static int scope_allows_package(json_t *scope, const char *pkg) {
    if (!scope || scope->type != JSON_ARRAY) return 0;
    for (int i = 0; i < scope->v.arr.count; i++) {
        json_t *item = scope->v.arr.items[i];
        if (!item || item->type != JSON_STRING || !item->v.s) continue;
        const char *s = item->v.s;
        if (strcmp(s, "all") == 0 || strcmp(s, "*") == 0) return 1;
        if (strcmp(s, pkg) == 0) return 1;
        size_t slen = strlen(s);
        if (slen > 1 && s[slen - 1] == '*') {
            /* prefix match: e.g. "k1os/..." matches trailing wildcard */
            char *prefix = malloc(slen);
            memcpy(prefix, s, slen - 1);
            prefix[slen - 1] = '\0';
            if (strncmp(pkg, prefix, slen - 1) == 0) {
                free(prefix);
                return 1;
            }
            free(prefix);
        }
    }
    return 0;
}

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
    int    error;
} nodecert_jbuf_t;

static void jbuf_append_bytes(nodecert_jbuf_t *jb, const char *s, size_t n) {
    if (jb->error || n == 0) return;
    while (jb->len + n + 1 > jb->cap) {
        size_t ncap = jb->cap ? jb->cap * 2 : 4096;
        char *nbuf = realloc(jb->buf, ncap);
        if (!nbuf) { jb->error = WARP_ERR_IO; return; }
        jb->buf = nbuf;
        jb->cap = ncap;
    }
    memcpy(jb->buf + jb->len, s, n);
    jb->len += n;
    jb->buf[jb->len] = '\0';
}

static void jbuf_append_str(nodecert_jbuf_t *jb, const char *s) {
    jbuf_append_bytes(jb, s, strlen(s));
}

static void nodecert_json_serialize(json_t *node, nodecert_jbuf_t *jb) {
    if (jb->error) return;
    if (!node) { jbuf_append_str(jb, "null"); return; }
    switch (node->type) {
        case JSON_NULL: jbuf_append_str(jb, "null"); break;
        case JSON_BOOL: jbuf_append_str(jb, node->v.b ? "true" : "false"); break;
        case JSON_NUMBER: {
            char tmp[64];
            int n = snprintf(tmp, sizeof(tmp), "%.0f", node->v.n);
            if (n > 0) jbuf_append_bytes(jb, tmp, (size_t)n);
            break;
        }
        case JSON_STRING:
            jbuf_append_bytes(jb, "\"", 1);
            for (const char *p = node->v.s; *p && !jb->error; p++) {
                switch (*p) {
                    case '"':  jbuf_append_str(jb, "\\\""); break;
                    case '\\': jbuf_append_str(jb, "\\\\"); break;
                    case '\n': jbuf_append_str(jb, "\\n");  break;
                    case '\r': jbuf_append_str(jb, "\\r");  break;
                    case '\t': jbuf_append_str(jb, "\\t");  break;
                    default:
                        if ((unsigned char)*p < 0x20) {
                            char esc[8];
                            snprintf(esc, sizeof(esc), "\\u%04x", (unsigned char)*p);
                            jbuf_append_str(jb, esc);
                        } else {
                            jbuf_append_bytes(jb, p, 1);
                        }
                        break;
                }
            }
            jbuf_append_bytes(jb, "\"", 1);
            break;
        case JSON_ARRAY:
            jbuf_append_bytes(jb, "[", 1);
            for (int i = 0; i < node->v.arr.count && !jb->error; i++) {
                if (i > 0) jbuf_append_bytes(jb, ",", 1);
                nodecert_json_serialize(node->v.arr.items[i], jb);
            }
            jbuf_append_bytes(jb, "]", 1);
            break;
        case JSON_OBJECT:
            jbuf_append_bytes(jb, "{", 1);
            for (int i = 0; i < node->v.arr.count && !jb->error; i++) {
                json_t *item = node->v.arr.items[i];
                if (i > 0) jbuf_append_bytes(jb, ",", 1);
                if (item->key) {
                    jbuf_append_bytes(jb, "\"", 1);
                    jbuf_append_str(jb, item->key);
                    jbuf_append_str(jb, "\":");
                }
                nodecert_json_serialize(item, jb);
            }
            jbuf_append_bytes(jb, "}", 1);
            break;
    }
}

static int write_json_canonical(json_t *obj, char **out_str, size_t *out_len) {
    nodecert_jbuf_t jb = {0};
    jb.cap = 4096;
    jb.buf = malloc(jb.cap);
    if (!jb.buf) return WARP_ERR_IO;
    jb.buf[0] = '\0';

    nodecert_json_serialize(obj, &jb);
    if (jb.error) {
        free(jb.buf);
        return jb.error;
    }
    *out_str = jb.buf;
    *out_len = jb.len;
    return WARP_OK;
}

/* ── cert schema version ── */
#define NODE_CERT_SCHEMA 1
#define REVOKED_SCHEMA   1

/* ── subcommands ────────────────────────────────────────────────── */

static int cmd_node_keygen(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: warp node keygen <out_prefix>\n");
        return WARP_ERR_ARGS;
    }
    const char *prefix = argv[1];
    char priv_path[512], pub_path[512];
    snprintf(priv_path, sizeof(priv_path), "%s.priv", prefix);
    snprintf(pub_path, sizeof(pub_path), "%s.pub", prefix);

    if (warp_keygen(priv_path, pub_path) != WARP_OK) {
        warp_err("Failed to generate node keypair");
        return WARP_ERR_IO;
    }

    /* Print public key */
    size_t n = 0;
    char *pub_hex = read_file(pub_path, &n);
    if (pub_hex) {
        printf("%s\n", pub_hex);
        free(pub_hex);
    }
    return WARP_OK;
}

static int cmd_node_sign_cert(int argc, char **argv) {
    const char *repo_key_file = NULL;
    const char *node_pubkey_arg = NULL;
    const char *node_id = NULL;
    const char *out_file = NULL;
    const char *repo_name = WARP_DEFAULT_REPO;
    long days = 90;
    long expires_unix = 0;
    const char *scope_str = "all";
    unsigned long long serial = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--repo-key") == 0 && i + 1 < argc) {
            repo_key_file = argv[++i];
        } else if (strcmp(argv[i], "--node-pubkey") == 0 && i + 1 < argc) {
            node_pubkey_arg = argv[++i];
        } else if (strcmp(argv[i], "--node-id") == 0 && i + 1 < argc) {
            node_id = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_file = argv[++i];
        } else if (strcmp(argv[i], "--repo") == 0 && i + 1 < argc) {
            repo_name = argv[++i];
        } else if (strcmp(argv[i], "--days") == 0 && i + 1 < argc) {
            days = strtol(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--expires-unix") == 0 && i + 1 < argc) {
            expires_unix = strtol(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--scope") == 0 && i + 1 < argc) {
            scope_str = argv[++i];
        } else if (strcmp(argv[i], "--serial") == 0 && i + 1 < argc) {
            serial = strtoull(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return WARP_ERR_ARGS;
        }
    }

    if (!repo_key_file || !node_pubkey_arg || !node_id || !out_file) {
        fprintf(stderr,
            "Usage: warp node sign-cert --repo-key <priv_key_file> --node-pubkey <hex64_or_file> "
            "--node-id <id> --out <cert.json> [--repo <name>] [--days <N>] "
            "[--expires-unix <ts>] [--scope <all|pkg1,pkg2|ns:*>] [--serial <u64>]\n");
        return WARP_ERR_ARGS;
    }

    /* Read node public key */
    uint8_t node_pub[32];
    if (read_pubkey_hex(node_pubkey_arg, node_pub) != WARP_OK) {
        warp_err("Invalid node public key: %s", node_pubkey_arg);
        return WARP_ERR_INVAL;
    }

    /* Build cert JSON */
    json_t *cert = node_new(JSON_OBJECT);
    if (!cert) return WARP_ERR_IO;

    json_t *schema = node_new(JSON_NUMBER);
    schema->v.n = NODE_CERT_SCHEMA;
    schema->key = strdup("schema");
    json_t *serial_j = node_new(JSON_NUMBER);
    if (serial == 0) {
        /* Default: timestamp-based monotonic */
        serial = (unsigned long long)time(NULL) * 1000 + (unsigned long long)(rand() % 1000);
    }
    serial_j->v.n = (double)serial;
    serial_j->key = strdup("serial");
    json_t *node_id_j = node_new(JSON_STRING);
    node_id_j->v.s = strdup(node_id);
    node_id_j->key = strdup("node_id");
    json_t *node_pubkey_j = node_new(JSON_STRING);
    node_pubkey_j->v.s = malloc(65);
    {
        static const char hx[] = "0123456789abcdef";
        for (int i = 0; i < 32; i++) {
            node_pubkey_j->v.s[2*i] = hx[node_pub[i] >> 4];
            node_pubkey_j->v.s[2*i+1] = hx[node_pub[i] & 15];
        }
        node_pubkey_j->v.s[64] = '\0';
    }
    node_pubkey_j->key = strdup("node_pubkey");
    json_t *repo_j = node_new(JSON_STRING);
    repo_j->v.s = strdup(repo_name);
    repo_j->key = strdup("repo");
    json_t *scope_j = NULL;
    parse_scope(scope_str, &scope_j);
    scope_j->key = strdup("scope");
    time_t now = time(NULL);
    json_t *issued_j = node_new(JSON_NUMBER);
    issued_j->v.n = (double)now;
    issued_j->key = strdup("issued_at");
    json_t *expires_j = node_new(JSON_NUMBER);
    if (expires_unix > 0) {
        expires_j->v.n = (double)expires_unix;
    } else {
        expires_j->v.n = (double)(now + days * 86400L);
    }
    expires_j->key = strdup("expires");

    /* Add to object in canonical order */
    int cap = 16;
    cert->v.arr.items = malloc(cap * sizeof(json_t*));
    cert->v.arr.items[cert->v.arr.count++] = schema;
    cert->v.arr.items[cert->v.arr.count++] = serial_j;
    cert->v.arr.items[cert->v.arr.count++] = node_id_j;
    cert->v.arr.items[cert->v.arr.count++] = node_pubkey_j;
    cert->v.arr.items[cert->v.arr.count++] = repo_j;
    cert->v.arr.items[cert->v.arr.count++] = scope_j;
    cert->v.arr.items[cert->v.arr.count++] = issued_j;
    cert->v.arr.items[cert->v.arr.count++] = expires_j;

    /* Serialize to canonical JSON */
    char *cert_json = NULL;
    size_t cert_len = 0;
    if (write_json_canonical(cert, &cert_json, &cert_len) != WARP_OK) {
        json_free(cert);
        return WARP_ERR_IO;
    }

    /* Write cert.json atomically */
    if (write_file_atomic(out_file, cert_json, cert_len, 0644) != WARP_OK) {
        free(cert_json);
        json_free(cert);
        warp_err("Failed to write cert file");
        return WARP_ERR_IO;
    }

    /* Sign the cert with repo private key */
    char sig_b64[128];
    if (warp_sign_file(out_file, repo_key_file, sig_b64) != WARP_OK) {
        free(cert_json);
        json_free(cert);
        warp_err("Failed to sign certificate");
        return WARP_ERR_SIG;
    }

    /* Write detached signature */
    char sig_path[512];
    snprintf(sig_path, sizeof(sig_path), "%s.sig", out_file);
    FILE *f = fopen(sig_path, "w");
    if (!f) {
        free(cert_json);
        json_free(cert);
        return WARP_ERR_IO;
    }
    fprintf(f, "%s\n", sig_b64);
    fclose(f);

    free(cert_json);
    json_free(cert);
    warp_ok("Signed node certificate: %s (serial %llu)", out_file, serial);
    return WARP_OK;
}

static int cmd_node_verify_cert(int argc, char **argv) {
    const char *cert_file = NULL;
    const char *repo_pubkey_arg = NULL;
    const char *sig_file = NULL;
    const char *revoked_file = NULL;
    const char *package = NULL;

    if (argc < 2) {
        fprintf(stderr, "Usage: warp node verify-cert <cert.json> --repo-pubkey <hex64_or_file> [--sig <cert.json.sig>] [--revoked <revoked.json>] [--package <pkg_name>]\n");
        return WARP_ERR_ARGS;
    }
    cert_file = argv[1];

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--repo-pubkey") == 0 && i + 1 < argc) {
            repo_pubkey_arg = argv[++i];
        } else if (strcmp(argv[i], "--sig") == 0 && i + 1 < argc) {
            sig_file = argv[++i];
        } else if (strcmp(argv[i], "--revoked") == 0 && i + 1 < argc) {
            revoked_file = argv[++i];
        } else if (strcmp(argv[i], "--package") == 0 && i + 1 < argc) {
            package = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return WARP_ERR_ARGS;
        }
    }

    if (!repo_pubkey_arg) {
        fprintf(stderr, "--repo-pubkey is required\n");
        return WARP_ERR_ARGS;
    }

    /* Read repo public key */
    uint8_t repo_pub[32];
    if (read_pubkey_hex(repo_pubkey_arg, repo_pub) != WARP_OK) {
        warp_err("Invalid repo public key: %s", repo_pubkey_arg);
        return WARP_ERR_INVAL;
    }

    /* Read cert file */
    size_t cert_len = 0;
    char *cert_json = read_file(cert_file, &cert_len);
    if (!cert_json) {
        warp_err("Cannot read cert file: %s", cert_file);
        return WARP_ERR_IO;
    }

    /* Parse JSON */
    json_t *cert = json_parse(cert_json);
    if (!cert) {
        free(cert_json);
        warp_err("Invalid JSON in cert file");
        return WARP_ERR_JSON;
    }

    /* 1. Verify signature */
    if (!sig_file) {
        /* Default to <cert>.sig */
        sig_file = malloc(strlen(cert_file) + 5);
        sprintf((char*)sig_file, "%s.sig", cert_file);
    }
    size_t sig_len = 0;
    char *sig_b64 = read_file(sig_file, &sig_len);
    if (!sig_b64) {
        free(cert_json);
        json_free(cert);
        warp_err("Cannot read signature file: %s", sig_file);
        return WARP_ERR_IO;
    }

    if (warp_verify_sig_with_key(cert_json, sig_b64, repo_pub) != WARP_OK) {
        free(cert_json);
        free(sig_b64);
        json_free(cert);
        warp_err("Signature verification failed");
        return WARP_ERR_SIG;
    }
    free(sig_b64);

    /* 2. Validate JSON structure */
    int schema = (int)json_num(cert, "schema", -1);
    if (schema != NODE_CERT_SCHEMA) {
        free(cert_json);
        json_free(cert);
        warp_err("Invalid schema version: %d (expected %d)", schema, NODE_CERT_SCHEMA);
        return WARP_ERR_JSON;
    }

    const char *node_id = json_str(cert, "node_id", "");
    if (!node_id[0]) {
        free(cert_json);
        json_free(cert);
        warp_err("Empty node_id");
        return WARP_ERR_JSON;
    }

    const char *node_pubkey_hex = json_str(cert, "node_pubkey", "");
    if (strlen(node_pubkey_hex) != 64) {
        free(cert_json);
        json_free(cert);
        warp_err("Invalid node_pubkey: must be 64 hex chars");
        return WARP_ERR_JSON;
    }

    double serial_d = json_num(cert, "serial", -1);
    if (serial_d <= 0) {
        free(cert_json);
        json_free(cert);
        warp_err("Invalid serial: must be positive");
        return WARP_ERR_JSON;
    }
    unsigned long long serial = (unsigned long long)serial_d;

    /* 3. Check expiry */
    double expires_d = json_num(cert, "expires", 0);
    time_t now = time(NULL);
    if (now > (time_t)expires_d) {
        free(cert_json);
        json_free(cert);
        warp_err("Certificate expired (expires=%llu, now=%llu)", (unsigned long long)expires_d, (unsigned long long)now);
        return WARP_ERR_SIG;
    }

    /* 4. Check revocation list if provided */
    if (revoked_file) {
        size_t rev_len = 0;
        char *rev_json = read_file(revoked_file, &rev_len);
        if (!rev_json) {
            free(cert_json);
            json_free(cert);
            warp_err("Cannot read revoked file: %s", revoked_file);
            return WARP_ERR_IO;
        }

        /* Verify revoked.json signature */
        char *rev_sig_path = malloc(strlen(revoked_file) + 5);
        sprintf(rev_sig_path, "%s.sig", revoked_file);
        size_t rev_sig_len = 0;
        char *rev_sig_b64 = read_file(rev_sig_path, &rev_sig_len);
        free(rev_sig_path);
        if (!rev_sig_b64) {
            free(cert_json);
            free(rev_json);
            json_free(cert);
            warp_err("Cannot read revoked signature file");
            return WARP_ERR_IO;
        }

        if (warp_verify_sig_with_key(rev_json, rev_sig_b64, repo_pub) != WARP_OK) {
            free(cert_json);
            free(rev_json);
            free(rev_sig_b64);
            json_free(cert);
            warp_err("Revocation list signature verification failed (tampered or unsigned)");
            return WARP_ERR_SIG;
        }
        free(rev_sig_b64);

        json_t *revoked = json_parse(rev_json);
        free(rev_json);
        if (!revoked) {
            free(cert_json);
            json_free(cert);
            warp_err("Invalid JSON in revoked file");
            return WARP_ERR_JSON;
        }

        int rev_schema = (int)json_num(revoked, "schema", -1);
        if (rev_schema != REVOKED_SCHEMA) {
            free(cert_json);
            json_free(cert);
            json_free(revoked);
            warp_err("Invalid revoked schema: %d", rev_schema);
            return WARP_ERR_JSON;
        }

        json_t *rev_list = json_get(revoked, "revoked");
        if (rev_list && rev_list->type == JSON_ARRAY) {
            for (int i = 0; i < rev_list->v.arr.count; i++) {
                json_t *entry = rev_list->v.arr.items[i];
                if (!entry || entry->type != JSON_OBJECT) continue;
                double entry_serial = json_num(entry, "serial", -1);
                const char *entry_pubkey = json_str(entry, "node_pubkey", "");
                if ((unsigned long long)entry_serial == serial ||
                    (entry_pubkey[0] && strcmp(entry_pubkey, node_pubkey_hex) == 0)) {
                    free(cert_json);
                    json_free(cert);
                    json_free(revoked);
                    warp_err("Certificate is revoked (serial=%llu)", serial);
                    return WARP_ERR_SIG;
                }
            }
        }
        json_free(revoked);
    }

    /* 5. Check package scope if provided */
    if (package) {
        json_t *scope = json_get(cert, "scope");
        if (!scope_allows_package(scope, package)) {
            free(cert_json);
            json_free(cert);
            warp_err("Package '%s' not allowed by certificate scope", package);
            return WARP_ERR_SIG;
        }
    }

    /* Success */
    const char *repo = json_str(cert, "repo", "");
    printf("OK: node=%s serial=%llu repo=%s expires=%llu\n",
           node_id, serial, repo, (unsigned long long)expires_d);

    free(cert_json);
    json_free(cert);
    return WARP_OK;
}

static int cmd_node_revoke(int argc, char **argv) {
    unsigned long long serial = 0;
    const char *node_pubkey_arg = NULL;
    const char *revoked_file = NULL;
    const char *repo_key_file = NULL;
    const char *reason = "";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--serial") == 0 && i + 1 < argc) {
            serial = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--node-pubkey") == 0 && i + 1 < argc) {
            node_pubkey_arg = argv[++i];
        } else if (strcmp(argv[i], "--revoked") == 0 && i + 1 < argc) {
            revoked_file = argv[++i];
        } else if (strcmp(argv[i], "--repo-key") == 0 && i + 1 < argc) {
            repo_key_file = argv[++i];
        } else if (strcmp(argv[i], "--reason") == 0 && i + 1 < argc) {
            reason = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return WARP_ERR_ARGS;
        }
    }

    if (serial == 0 || !revoked_file || !repo_key_file) {
        fprintf(stderr,
            "Usage: warp node revoke --serial <u64> [--node-pubkey <hex64>] "
            "--revoked <revoked.json> --repo-key <priv_key_file> [--reason <text>]\n");
        return WARP_ERR_ARGS;
    }

    /* Read existing revoked.json or create new */
    json_t *revoked = NULL;
    int version = 0;
    size_t rev_len = 0;
    char *rev_json = read_file(revoked_file, &rev_len);
    if (rev_json) {
        revoked = json_parse(rev_json);
        free(rev_json);
        if (revoked) {
            version = (int)json_num(revoked, "version", 0);
            int schema = (int)json_num(revoked, "schema", -1);
            if (schema != REVOKED_SCHEMA) {
                json_free(revoked);
                revoked = NULL;
            }
        }
    }
    if (!revoked) {
        revoked = node_new(JSON_OBJECT);
        json_t *schema_j = node_new(JSON_NUMBER);
        schema_j->v.n = REVOKED_SCHEMA;
        schema_j->key = strdup("schema");
        json_t *ver_j = node_new(JSON_NUMBER);
        ver_j->v.n = 0;
        ver_j->key = strdup("version");
        json_t *rev_list = node_new(JSON_ARRAY);
        rev_list->key = strdup("revoked");
        int cap = 8;
        rev_list->v.arr.items = malloc(cap * sizeof(json_t*));
        revoked->v.arr.items = malloc(3 * sizeof(json_t*));
        revoked->v.arr.items[revoked->v.arr.count++] = schema_j;
        revoked->v.arr.items[revoked->v.arr.count++] = ver_j;
        revoked->v.arr.items[revoked->v.arr.count++] = rev_list;
    }
    version++;

    /* Update version */
    for (int i = 0; i < revoked->v.arr.count; i++) {
        json_t *item = revoked->v.arr.items[i];
        if (item && item->key && strcmp(item->key, "version") == 0) {
            item->v.n = (double)version;
            break;
        }
    }

    /* Get revoked list */
    json_t *rev_list = json_get(revoked, "revoked");
    if (!rev_list) {
        json_free(revoked);
        warp_err("Invalid revoked.json: missing revoked array");
        return WARP_ERR_JSON;
    }

    /* Add new entry */
    json_t *entry = node_new(JSON_OBJECT);
    json_t *serial_j = node_new(JSON_NUMBER);
    serial_j->v.n = (double)serial;
    serial_j->key = strdup("serial");
    json_t *pubkey_j = node_new(JSON_STRING);
    if (node_pubkey_arg) {
        pubkey_j->v.s = strdup(node_pubkey_arg);
    } else {
        pubkey_j->v.s = strdup("");
    }
    pubkey_j->key = strdup("node_pubkey");
    json_t *revoked_at_j = node_new(JSON_NUMBER);
    revoked_at_j->v.n = (double)time(NULL);
    revoked_at_j->key = strdup("revoked_at");
    json_t *reason_j = node_new(JSON_STRING);
    reason_j->v.s = strdup(reason);
    reason_j->key = strdup("reason");

    entry->v.arr.items = malloc(4 * sizeof(json_t*));
    entry->v.arr.items[entry->v.arr.count++] = serial_j;
    entry->v.arr.items[entry->v.arr.count++] = pubkey_j;
    entry->v.arr.items[entry->v.arr.count++] = revoked_at_j;
    entry->v.arr.items[entry->v.arr.count++] = reason_j;

    rev_list->v.arr.items = realloc(rev_list->v.arr.items,
        (rev_list->v.arr.count + 1) * sizeof(json_t*));
    rev_list->v.arr.items[rev_list->v.arr.count++] = entry;

    /* Serialize and write atomically */
    char *out_json = NULL;
    size_t out_len = 0;
    if (write_json_canonical(revoked, &out_json, &out_len) != WARP_OK) {
        json_free(revoked);
        return WARP_ERR_IO;
    }

    if (write_file_atomic(revoked_file, out_json, out_len, 0644) != WARP_OK) {
        free(out_json);
        json_free(revoked);
        warp_err("Failed to write revoked file");
        return WARP_ERR_IO;
    }

    /* Sign the revoked list */
    char sig_b64[128];
    if (warp_sign_file(revoked_file, repo_key_file, sig_b64) != WARP_OK) {
        free(out_json);
        json_free(revoked);
        warp_err("Failed to sign revoked list");
        return WARP_ERR_SIG;
    }

    char sig_path[512];
    snprintf(sig_path, sizeof(sig_path), "%s.sig", revoked_file);
    FILE *f = fopen(sig_path, "w");
    if (!f) {
        free(out_json);
        json_free(revoked);
        return WARP_ERR_IO;
    }
    fprintf(f, "%s\n", sig_b64);
    fclose(f);

    free(out_json);
    json_free(revoked);
    warp_ok("Revoked certificate serial %llu (version %d)", serial, version);
    return WARP_OK;
}

/* ── NEW SUBCOMMANDS FOR NODE JOIN/APPROVE/RENEW/SYNC ────────────── */

/* join: warp node join --node-key <node.priv> --node-id <id> --repo <name> --out <join-req.json> [--scope <all|pkg1,pkg2|ns:*>] */
static int cmd_node_join(int argc, char **argv) {
    const char *node_key_file = NULL;
    const char *node_id = NULL;
    const char *repo_name = NULL;
    const char *out_file = NULL;
    const char *scope_str = "all";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--node-key") == 0 && i + 1 < argc) {
            node_key_file = argv[++i];
        } else if (strcmp(argv[i], "--node-id") == 0 && i + 1 < argc) {
            node_id = argv[++i];
        } else if (strcmp(argv[i], "--repo") == 0 && i + 1 < argc) {
            repo_name = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_file = argv[++i];
        } else if (strcmp(argv[i], "--scope") == 0 && i + 1 < argc) {
            scope_str = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return WARP_ERR_ARGS;
        }
    }

    if (!node_key_file || !node_id || !repo_name || !out_file) {
        fprintf(stderr,
            "Usage: warp node join --node-key <node.priv> --node-id <id> --repo <name> --out <join-req.json> [--scope <all|pkg1,pkg2|ns:*>]\n");
        return WARP_ERR_ARGS;
    }

    /* Derive node public key from private key */
    uint8_t node_pub[32];
    if (warp_pubkey_of(node_key_file, node_pub) != WARP_OK) {
        warp_err("Failed to derive public key from node private key");
        return WARP_ERR_SIG;
    }

    /* Build join request JSON */
    json_t *join_req = node_new(JSON_OBJECT);
    if (!join_req) return WARP_ERR_IO;

    json_t *schema = node_new(JSON_NUMBER);
    schema->v.n = 1;
    schema->key = strdup("schema");

    json_t *node_id_j = node_new(JSON_STRING);
    node_id_j->v.s = strdup(node_id);
    node_id_j->key = strdup("node_id");

    json_t *node_pubkey_j = node_new(JSON_STRING);
    node_pubkey_j->v.s = malloc(65);
    {
        static const char hx[] = "0123456789abcdef";
        for (int i = 0; i < 32; i++) {
            node_pubkey_j->v.s[2*i] = hx[node_pub[i] >> 4];
            node_pubkey_j->v.s[2*i+1] = hx[node_pub[i] & 15];
        }
        node_pubkey_j->v.s[64] = '\0';
    }
    node_pubkey_j->key = strdup("node_pubkey");

    json_t *repo_j = node_new(JSON_STRING);
    repo_j->v.s = strdup(repo_name);
    repo_j->key = strdup("repo");

    json_t *scope_j = NULL;
    parse_scope(scope_str, &scope_j);
    scope_j->key = strdup("requested_scope");

    time_t now = time(NULL);
    json_t *requested_at_j = node_new(JSON_NUMBER);
    requested_at_j->v.n = (double)now;
    requested_at_j->key = strdup("requested_at");

    int cap = 16;
    join_req->v.arr.items = malloc(cap * sizeof(json_t*));
    join_req->v.arr.items[join_req->v.arr.count++] = schema;
    join_req->v.arr.items[join_req->v.arr.count++] = node_id_j;
    join_req->v.arr.items[join_req->v.arr.count++] = node_pubkey_j;
    join_req->v.arr.items[join_req->v.arr.count++] = repo_j;
    join_req->v.arr.items[join_req->v.arr.count++] = scope_j;
    join_req->v.arr.items[join_req->v.arr.count++] = requested_at_j;

    /* Serialize to canonical JSON */
    char *join_json = NULL;
    size_t join_len = 0;
    if (write_json_canonical(join_req, &join_json, &join_len) != WARP_OK) {
        json_free(join_req);
        return WARP_ERR_IO;
    }

    /* Write join request atomically */
    if (write_file_atomic(out_file, join_json, join_len, 0644) != WARP_OK) {
        free(join_json);
        json_free(join_req);
        warp_err("Failed to write join request file");
        return WARP_ERR_IO;
    }

    /* Sign the join request with node private key */
    char sig_b64[128];
    if (warp_sign_file(out_file, node_key_file, sig_b64) != WARP_OK) {
        free(join_json);
        json_free(join_req);
        warp_err("Failed to sign join request");
        return WARP_ERR_SIG;
    }

    /* Write detached signature */
    char sig_path[512];
    snprintf(sig_path, sizeof(sig_path), "%s.sig", out_file);
    FILE *f = fopen(sig_path, "w");
    if (!f) {
        free(join_json);
        json_free(join_req);
        return WARP_ERR_IO;
    }
    fprintf(f, "%s\n", sig_b64);
    fclose(f);

    free(join_json);
    json_free(join_req);
    warp_ok("Generated join request: %s (node=%s, pubkey=%s)", out_file, node_id, node_pubkey_j->v.s);
    return WARP_OK;
}

/* approve: warp node approve <join-req.json> --repo-key <repo.priv> --out <cert.json> [--sig <join-req.json.sig>] [--days <N>] [--expires-unix <ts>] [--scope <override>] [--serial <u64>] */
static int cmd_node_approve(int argc, char **argv) {
    const char *join_req_file = NULL;
    const char *repo_key_file = NULL;
    const char *out_file = NULL;
    const char *sig_file = NULL;
    long days = 90;
    long expires_unix = 0;
    const char *scope_override = NULL;
    unsigned long long serial = 0;

    if (argc < 2) {
        fprintf(stderr,
            "Usage: warp node approve <join-req.json> --repo-key <repo.priv> --out <cert.json> [--sig <join-req.json.sig>] [--days <N>] [--expires-unix <ts>] [--scope <override>] [--serial <u64>]\n");
        return WARP_ERR_ARGS;
    }
    join_req_file = argv[1];

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--repo-key") == 0 && i + 1 < argc) {
            repo_key_file = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_file = argv[++i];
        } else if (strcmp(argv[i], "--sig") == 0 && i + 1 < argc) {
            sig_file = argv[++i];
        } else if (strcmp(argv[i], "--days") == 0 && i + 1 < argc) {
            days = strtol(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--expires-unix") == 0 && i + 1 < argc) {
            expires_unix = strtol(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--scope") == 0 && i + 1 < argc) {
            scope_override = argv[++i];
        } else if (strcmp(argv[i], "--serial") == 0 && i + 1 < argc) {
            serial = strtoull(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return WARP_ERR_ARGS;
        }
    }

    if (!repo_key_file || !out_file) {
        fprintf(stderr,
            "Usage: warp node approve <join-req.json> --repo-key <repo.priv> --out <cert.json> [--sig <join-req.json.sig>] [--days <N>] [--expires-unix <ts>] [--scope <override>] [--serial <u64>]\n");
        return WARP_ERR_ARGS;
    }

    /* Read join request */
    size_t join_len = 0;
    char *join_json = read_file(join_req_file, &join_len);
    if (!join_json) {
        warp_err("Cannot read join request file: %s", join_req_file);
        return WARP_ERR_IO;
    }

    /* Parse JSON */
    json_t *join_req = json_parse(join_json);
    if (!join_req) {
        free(join_json);
        warp_err("Invalid JSON in join request file");
        return WARP_ERR_JSON;
    }

    /* 1. Validate schema == 1 */
    int schema = (int)json_num(join_req, "schema", -1);
    if (schema != 1) {
        free(join_json);
        json_free(join_req);
        warp_err("Invalid schema version: %d (expected 1)", schema);
        return WARP_ERR_JSON;
    }

    /* 2. Validate required fields */
    const char *node_id = json_str(join_req, "node_id", "");
    if (!node_id[0]) {
        free(join_json);
        json_free(join_req);
        warp_err("Empty node_id in join request");
        return WARP_ERR_JSON;
    }

    const char *node_pubkey_hex = json_str(join_req, "node_pubkey", "");
    if (strlen(node_pubkey_hex) != 64) {
        free(join_json);
        json_free(join_req);
        warp_err("Invalid node_pubkey: must be 64 hex chars");
        return WARP_ERR_JSON;
    }

    const char *repo_name = json_str(join_req, "repo", "");
    if (!repo_name[0]) {
        free(join_json);
        json_free(join_req);
        warp_err("Empty repo in join request");
        return WARP_ERR_JSON;
    }

    json_t *requested_scope = json_get(join_req, "requested_scope");
    if (!requested_scope || requested_scope->type != JSON_ARRAY || requested_scope->v.arr.count == 0) {
        free(join_json);
        json_free(join_req);
        warp_err("Missing or empty requested_scope in join request");
        return WARP_ERR_JSON;
    }

    /* 3. Verify join request signature against node_pubkey */
    if (!sig_file) {
        sig_file = malloc(strlen(join_req_file) + 5);
        sprintf((char*)sig_file, "%s.sig", join_req_file);
    }
    size_t sig_len = 0;
    char *sig_b64 = read_file(sig_file, &sig_len);
    if (!sig_b64) {
        free(join_json);
        json_free(join_req);
        warp_err("Cannot read signature file: %s", sig_file);
        return WARP_ERR_IO;
    }

    /* Decode node_pubkey from hex */
    uint8_t node_pub[32];
    if (warp_hex_decode(node_pubkey_hex, node_pub, 32, NULL) != WARP_OK) {
        free(join_json);
        free(sig_b64);
        json_free(join_req);
        warp_err("Invalid node_pubkey hex");
        return WARP_ERR_INVAL;
    }

    if (warp_verify_sig_with_key(join_json, sig_b64, node_pub) != WARP_OK) {
        free(join_json);
        free(sig_b64);
        json_free(join_req);
        warp_err("Join request signature verification failed (forged or unsigned)");
        return WARP_ERR_SIG;
    }
    free(sig_b64);

    /* 4. Determine scope to use */
    json_t *scope_to_use = NULL;
    if (scope_override) {
        parse_scope(scope_override, &scope_to_use);
    } else {
        /* Deep copy requested_scope */
        scope_to_use = node_new(JSON_ARRAY);
        scope_to_use->v.arr.count = requested_scope->v.arr.count;
        scope_to_use->v.arr.items = malloc(requested_scope->v.arr.count * sizeof(json_t*));
        for (int i = 0; i < requested_scope->v.arr.count; i++) {
            json_t *item = requested_scope->v.arr.items[i];
            json_t *copy = node_new(JSON_STRING);
            copy->v.s = strdup(item->v.s);
            scope_to_use->v.arr.items[i] = copy;
        }
    }

    /* 5. Build certificate (same format as sign-cert) */
    json_t *cert = node_new(JSON_OBJECT);
    if (!cert) {
        free(join_json);
        json_free(join_req);
        json_free(scope_to_use);
        return WARP_ERR_IO;
    }

    json_t *cert_schema = node_new(JSON_NUMBER);
    cert_schema->v.n = NODE_CERT_SCHEMA;
    cert_schema->key = strdup("schema");

    json_t *cert_serial = node_new(JSON_NUMBER);
    if (serial == 0) {
        serial = (unsigned long long)time(NULL) * 1000 + (unsigned long long)(rand() % 1000);
    }
    cert_serial->v.n = (double)serial;
    cert_serial->key = strdup("serial");

    json_t *cert_node_id = node_new(JSON_STRING);
    cert_node_id->v.s = strdup(node_id);
    cert_node_id->key = strdup("node_id");

    json_t *cert_node_pubkey = node_new(JSON_STRING);
    cert_node_pubkey->v.s = strdup(node_pubkey_hex);
    cert_node_pubkey->key = strdup("node_pubkey");

    json_t *cert_repo = node_new(JSON_STRING);
    cert_repo->v.s = strdup(repo_name);
    cert_repo->key = strdup("repo");

    scope_to_use->key = strdup("scope");

    time_t now = time(NULL);
    json_t *cert_issued = node_new(JSON_NUMBER);
    cert_issued->v.n = (double)now;
    cert_issued->key = strdup("issued_at");

    json_t *cert_expires = node_new(JSON_NUMBER);
    if (expires_unix > 0) {
        cert_expires->v.n = (double)expires_unix;
    } else {
        cert_expires->v.n = (double)(now + days * 86400L);
    }
    cert_expires->key = strdup("expires");

    cert->v.arr.items = malloc(8 * sizeof(json_t*));
    cert->v.arr.items[cert->v.arr.count++] = cert_schema;
    cert->v.arr.items[cert->v.arr.count++] = cert_serial;
    cert->v.arr.items[cert->v.arr.count++] = cert_node_id;
    cert->v.arr.items[cert->v.arr.count++] = cert_node_pubkey;
    cert->v.arr.items[cert->v.arr.count++] = cert_repo;
    cert->v.arr.items[cert->v.arr.count++] = scope_to_use;
    cert->v.arr.items[cert->v.arr.count++] = cert_issued;
    cert->v.arr.items[cert->v.arr.count++] = cert_expires;

    /* Serialize to canonical JSON */
    char *cert_json = NULL;
    size_t cert_len = 0;
    if (write_json_canonical(cert, &cert_json, &cert_len) != WARP_OK) {
        free(join_json);
        json_free(join_req);
        json_free(cert);
        return WARP_ERR_IO;
    }

    /* Write cert.json atomically */
    if (write_file_atomic(out_file, cert_json, cert_len, 0644) != WARP_OK) {
        free(join_json);
        free(cert_json);
        json_free(join_req);
        json_free(cert);
        warp_err("Failed to write certificate file");
        return WARP_ERR_IO;
    }

    /* Sign the cert with repo private key */
    char cert_sig_b64[128];
    if (warp_sign_file(out_file, repo_key_file, cert_sig_b64) != WARP_OK) {
        free(join_json);
        free(cert_json);
        json_free(join_req);
        json_free(cert);
        warp_err("Failed to sign certificate");
        return WARP_ERR_SIG;
    }

    /* Write detached signature */
    char cert_sig_path[512];
    snprintf(cert_sig_path, sizeof(cert_sig_path), "%s.sig", out_file);
    FILE *f = fopen(cert_sig_path, "w");
    if (!f) {
        free(join_json);
        free(cert_json);
        json_free(join_req);
        json_free(cert);
        return WARP_ERR_IO;
    }
    fprintf(f, "%s\n", cert_sig_b64);
    fclose(f);

    free(join_json);
    free(cert_json);
    json_free(join_req);
    json_free(cert);
    warp_ok("Approved join request -> certificate: %s (serial %llu)", out_file, serial);
    return WARP_OK;
}

/* renew: warp node renew --cert <cert.json> --repo-key <repo.priv> [--repo-pubkey <hex64>] [--threshold-days <N>] [--days <M>] [--out <new-cert.json>] [--force] */
static int cmd_node_renew(int argc, char **argv) {
    const char *cert_file = NULL;
    const char *repo_key_file = NULL;
    const char *repo_pubkey_arg = NULL;
    long threshold_days = 30;
    long days = 90;
    const char *out_file = NULL;
    int force = 0;

    if (argc < 2) {
        fprintf(stderr,
            "Usage: warp node renew --cert <cert.json> --repo-key <repo.priv> [--repo-pubkey <hex64>] [--threshold-days <N>] [--days <M>] [--out <new-cert.json>] [--force]\n");
        return WARP_ERR_ARGS;
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cert") == 0 && i + 1 < argc) {
            cert_file = argv[++i];
        } else if (strcmp(argv[i], "--repo-key") == 0 && i + 1 < argc) {
            repo_key_file = argv[++i];
        } else if (strcmp(argv[i], "--repo-pubkey") == 0 && i + 1 < argc) {
            repo_pubkey_arg = argv[++i];
        } else if (strcmp(argv[i], "--threshold-days") == 0 && i + 1 < argc) {
            threshold_days = strtol(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--days") == 0 && i + 1 < argc) {
            days = strtol(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_file = argv[++i];
        } else if (strcmp(argv[i], "--force") == 0) {
            force = 1;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return WARP_ERR_ARGS;
        }
    }

    if (!cert_file || !repo_key_file) {
        fprintf(stderr,
            "Usage: warp node renew --cert <cert.json> --repo-key <repo.priv> [--repo-pubkey <hex64>] [--threshold-days <N>] [--days <M>] [--out <new-cert.json>] [--force]\n");
        return WARP_ERR_ARGS;
    }

    if (!out_file) {
        out_file = cert_file;
    }

    /* Read and verify existing certificate */
    size_t cert_len = 0;
    char *cert_json = read_file(cert_file, &cert_len);
    if (!cert_json) {
        warp_err("Cannot read cert file: %s", cert_file);
        return WARP_ERR_IO;
    }

    json_t *cert = json_parse(cert_json);
    if (!cert) {
        free(cert_json);
        warp_err("Invalid JSON in cert file");
        return WARP_ERR_JSON;
    }

    /* Verify current signature against repo_pubkey */
    uint8_t repo_pub[32];
    if (repo_pubkey_arg) {
        if (read_pubkey_hex(repo_pubkey_arg, repo_pub) != WARP_OK) {
            free(cert_json);
            json_free(cert);
            warp_err("Invalid repo public key: %s", repo_pubkey_arg);
            return WARP_ERR_INVAL;
        }
    } else {
        /* Derive from repo_key_file */
        if (warp_pubkey_of(repo_key_file, repo_pub) != WARP_OK) {
            free(cert_json);
            json_free(cert);
            warp_err("Failed to derive public key from repo private key");
            return WARP_ERR_SIG;
        }
    }

    char sig_path[512];
    snprintf(sig_path, sizeof(sig_path), "%s.sig", cert_file);
    size_t sig_len = 0;
    char *sig_b64 = read_file(sig_path, &sig_len);
    if (!sig_b64) {
        free(cert_json);
        json_free(cert);
        warp_err("Cannot read cert signature file: %s", sig_path);
        return WARP_ERR_IO;
    }

    if (warp_verify_sig_with_key(cert_json, sig_b64, repo_pub) != WARP_OK) {
        free(cert_json);
        free(sig_b64);
        json_free(cert);
        warp_err("Current certificate signature verification failed");
        return WARP_ERR_SIG;
    }
    free(sig_b64);

    /* Check expiry and remaining lifetime */
    double expires_d = json_num(cert, "expires", 0);
    time_t now = time(NULL);
    long long remaining_sec = (long long)expires_d - (long long)now;
    long remaining_days = remaining_sec > 0 ? (long)(remaining_sec / 86400) : 0;

    /* Extract current fields (needed for both UP-TO-DATE and RENEWED paths) */
    const char *node_id = json_str(cert, "node_id", "");
    const char *node_pubkey_hex = json_str(cert, "node_pubkey", "");
    const char *repo_name = json_str(cert, "repo", "");
    json_t *scope = json_get(cert, "scope");
    double serial_d = json_num(cert, "serial", 0);
    unsigned long long serial = (unsigned long long)serial_d;
    unsigned long long new_serial = serial + 1;

    if (!force && remaining_sec > 0 && remaining_days > threshold_days) {
        /* Certificate is still valid for more than threshold days */
        free(cert_json);
        json_free(cert);
        printf("UP-TO-DATE: cert serial=%llu has %ld days left (threshold %ld)\n", serial, remaining_days, threshold_days);
        return WARP_OK;
    }

    /* Need to renew */

    /* Build new certificate with incremented serial, new issued_at, new expires */
    json_t *new_cert = node_new(JSON_OBJECT);
    if (!new_cert) {
        free(cert_json);
        json_free(cert);
        return WARP_ERR_IO;
    }

    json_t *new_schema = node_new(JSON_NUMBER);
    new_schema->v.n = NODE_CERT_SCHEMA;
    new_schema->key = strdup("schema");

    json_t *new_serial_j = node_new(JSON_NUMBER);
    new_serial_j->v.n = (double)new_serial;
    new_serial_j->key = strdup("serial");

    json_t *new_node_id = node_new(JSON_STRING);
    new_node_id->v.s = strdup(node_id);
    new_node_id->key = strdup("node_id");

    json_t *new_node_pubkey = node_new(JSON_STRING);
    new_node_pubkey->v.s = strdup(node_pubkey_hex);
    new_node_pubkey->key = strdup("node_pubkey");

    json_t *new_repo = node_new(JSON_STRING);
    new_repo->v.s = strdup(repo_name);
    new_repo->key = strdup("repo");

    /* Deep copy scope */
    json_t *new_scope = node_new(JSON_ARRAY);
    new_scope->v.arr.count = scope->v.arr.count;
    new_scope->v.arr.items = malloc(scope->v.arr.count * sizeof(json_t*));
    for (int i = 0; i < scope->v.arr.count; i++) {
        json_t *item = scope->v.arr.items[i];
        json_t *copy = node_new(JSON_STRING);
        copy->v.s = strdup(item->v.s);
        new_scope->v.arr.items[i] = copy;
    }
    new_scope->key = strdup("scope");

    json_t *new_issued = node_new(JSON_NUMBER);
    new_issued->v.n = (double)now;
    new_issued->key = strdup("issued_at");

    json_t *new_expires = node_new(JSON_NUMBER);
    new_expires->v.n = (double)(now + days * 86400L);
    new_expires->key = strdup("expires");

    new_cert->v.arr.items = malloc(8 * sizeof(json_t*));
    new_cert->v.arr.items[new_cert->v.arr.count++] = new_schema;
    new_cert->v.arr.items[new_cert->v.arr.count++] = new_serial_j;
    new_cert->v.arr.items[new_cert->v.arr.count++] = new_node_id;
    new_cert->v.arr.items[new_cert->v.arr.count++] = new_node_pubkey;
    new_cert->v.arr.items[new_cert->v.arr.count++] = new_repo;
    new_cert->v.arr.items[new_cert->v.arr.count++] = new_scope;
    new_cert->v.arr.items[new_cert->v.arr.count++] = new_issued;
    new_cert->v.arr.items[new_cert->v.arr.count++] = new_expires;

    /* Serialize to canonical JSON */
    char *new_cert_json = NULL;
    size_t new_cert_len = 0;
    if (write_json_canonical(new_cert, &new_cert_json, &new_cert_len) != WARP_OK) {
        free(cert_json);
        json_free(cert);
        json_free(new_cert);
        return WARP_ERR_IO;
    }

    /* Write new cert atomically */
    if (write_file_atomic(out_file, new_cert_json, new_cert_len, 0644) != WARP_OK) {
        free(cert_json);
        free(new_cert_json);
        json_free(cert);
        json_free(new_cert);
        warp_err("Failed to write renewed certificate file");
        return WARP_ERR_IO;
    }

    /* Sign the new cert with repo private key */
    char new_sig_b64[128];
    if (warp_sign_file(out_file, repo_key_file, new_sig_b64) != WARP_OK) {
        free(cert_json);
        free(new_cert_json);
        json_free(cert);
        json_free(new_cert);
        warp_err("Failed to sign renewed certificate");
        return WARP_ERR_SIG;
    }

    /* Write detached signature */
    char new_sig_path[512];
    snprintf(new_sig_path, sizeof(new_sig_path), "%s.sig", out_file);
    FILE *f = fopen(new_sig_path, "w");
    if (!f) {
        free(cert_json);
        free(new_cert_json);
        json_free(cert);
        json_free(new_cert);
        return WARP_ERR_IO;
    }
    fprintf(f, "%s\n", new_sig_b64);
    fclose(f);

    free(cert_json);
    free(new_cert_json);
    json_free(cert);
    json_free(new_cert);

    if (force || remaining_sec <= 0) {
        warp_ok("RENEWED: node=%s serial=%llu expires=%lld (was %s, %s)", 
                node_id, new_serial, (long long)(now + days * 86400L),
                remaining_sec <= 0 ? "expired" : "within threshold",
                force ? "forced" : "");
    } else {
        warp_ok("RENEWED: node=%s serial=%llu expires=%lld (within threshold)",
                node_id, new_serial, (long long)(now + days * 86400L));
    }
    return WARP_OK;
}

/* sync: warp node sync --repo-url <base_url> --repo-pubkey <hex64_or_file> --cert <cert.json> --dir <cache_dir> [--revoked <revoked.json>] */
static int cmd_node_sync(int argc, char **argv) {
    const char *repo_url = NULL;
    const char *repo_pubkey_arg = NULL;
    const char *cert_file = NULL;
    const char *cache_dir = NULL;
    const char *revoked_file = NULL;

    if (argc < 2) {
        fprintf(stderr,
            "Usage: warp node sync --repo-url <base_url> --repo-pubkey <hex64_or_file> --cert <cert.json> --dir <cache_dir> [--revoked <revoked.json>]\n");
        return WARP_ERR_ARGS;
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--repo-url") == 0 && i + 1 < argc) {
            repo_url = argv[++i];
        } else if (strcmp(argv[i], "--repo-pubkey") == 0 && i + 1 < argc) {
            repo_pubkey_arg = argv[++i];
        } else if (strcmp(argv[i], "--cert") == 0 && i + 1 < argc) {
            cert_file = argv[++i];
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            cache_dir = argv[++i];
        } else if (strcmp(argv[i], "--revoked") == 0 && i + 1 < argc) {
            revoked_file = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return WARP_ERR_ARGS;
        }
    }

    if (!repo_url || !repo_pubkey_arg || !cert_file || !cache_dir) {
        fprintf(stderr,
            "Usage: warp node sync --repo-url <base_url> --repo-pubkey <hex64_or_file> --cert <cert.json> --dir <cache_dir> [--revoked <revoked.json>]\n");
        return WARP_ERR_ARGS;
    }

    /* Read and verify certificate */
    size_t cert_len = 0;
    char *cert_json = read_file(cert_file, &cert_len);
    if (!cert_json) {
        warp_err("Cannot read cert file: %s", cert_file);
        return WARP_ERR_IO;
    }

    json_t *cert = json_parse(cert_json);
    if (!cert) {
        free(cert_json);
        warp_err("Invalid JSON in cert file");
        return WARP_ERR_JSON;
    }

    /* Read repo public key */
    uint8_t repo_pub[32];
    if (read_pubkey_hex(repo_pubkey_arg, repo_pub) != WARP_OK) {
        free(cert_json);
        json_free(cert);
        warp_err("Invalid repo public key: %s", repo_pubkey_arg);
        return WARP_ERR_INVAL;
    }

    /* Verify cert signature */
    char cert_sig_path[512];
    snprintf(cert_sig_path, sizeof(cert_sig_path), "%s.sig", cert_file);
    size_t sig_len = 0;
    char *sig_b64 = read_file(cert_sig_path, &sig_len);
    if (!sig_b64) {
        free(cert_json);
        json_free(cert);
        warp_err("Cannot read cert signature file: %s", cert_sig_path);
        return WARP_ERR_IO;
    }

    if (warp_verify_sig_with_key(cert_json, sig_b64, repo_pub) != WARP_OK) {
        free(cert_json);
        free(sig_b64);
        json_free(cert);
        warp_err("Certificate signature verification failed");
        return WARP_ERR_SIG;
    }
    free(sig_b64);

    /* Validate cert structure */
    int schema = (int)json_num(cert, "schema", -1);
    if (schema != NODE_CERT_SCHEMA) {
        free(cert_json);
        json_free(cert);
        warp_err("Invalid cert schema version: %d", schema);
        return WARP_ERR_JSON;
    }

    const char *node_id = json_str(cert, "node_id", "");
    if (!node_id[0]) {
        free(cert_json);
        json_free(cert);
        warp_err("Empty node_id in cert");
        return WARP_ERR_JSON;
    }

    double expires_d = json_num(cert, "expires", 0);
    time_t now = time(NULL);
    if (now > (time_t)expires_d) {
        free(cert_json);
        json_free(cert);
        warp_err("Certificate expired");
        return WARP_ERR_SIG;
    }

    /* Check revocation list if provided */
    if (revoked_file) {
        size_t rev_len = 0;
        char *rev_json = read_file(revoked_file, &rev_len);
        if (!rev_json) {
            free(cert_json);
            json_free(cert);
            warp_err("Cannot read revoked file: %s", revoked_file);
            return WARP_ERR_IO;
        }

        char rev_sig_path[512];
        snprintf(rev_sig_path, sizeof(rev_sig_path), "%s.sig", revoked_file);
        size_t rev_sig_len = 0;
        char *rev_sig_b64 = read_file(rev_sig_path, &rev_sig_len);
        if (!rev_sig_b64) {
            free(cert_json);
            free(rev_json);
            json_free(cert);
            warp_err("Cannot read revoked signature file");
            return WARP_ERR_IO;
        }

        if (warp_verify_sig_with_key(rev_json, rev_sig_b64, repo_pub) != WARP_OK) {
            free(cert_json);
            free(rev_json);
            free(rev_sig_b64);
            json_free(cert);
            warp_err("Revocation list signature verification failed");
            return WARP_ERR_SIG;
        }
        free(rev_sig_b64);

        json_t *revoked = json_parse(rev_json);
        free(rev_json);
        if (!revoked) {
            free(cert_json);
            json_free(cert);
            warp_err("Invalid JSON in revoked file");
            return WARP_ERR_JSON;
        }

        int rev_schema = (int)json_num(revoked, "schema", -1);
        if (rev_schema != REVOKED_SCHEMA) {
            free(cert_json);
            json_free(cert);
            json_free(revoked);
            warp_err("Invalid revoked schema: %d", rev_schema);
            return WARP_ERR_JSON;
        }

        json_t *rev_list = json_get(revoked, "revoked");
        if (rev_list && rev_list->type == JSON_ARRAY) {
            double serial_d = json_num(cert, "serial", 0);
            unsigned long long serial = (unsigned long long)serial_d;
            const char *node_pubkey_hex = json_str(cert, "node_pubkey", "");
            for (int i = 0; i < rev_list->v.arr.count; i++) {
                json_t *entry = rev_list->v.arr.items[i];
                if (!entry || entry->type != JSON_OBJECT) continue;
                double entry_serial = json_num(entry, "serial", -1);
                const char *entry_pubkey = json_str(entry, "node_pubkey", "");
                if ((unsigned long long)entry_serial == serial ||
                    (entry_pubkey[0] && strcmp(entry_pubkey, node_pubkey_hex) == 0)) {
                    free(cert_json);
                    json_free(cert);
                    json_free(revoked);
                    warp_err("Certificate is revoked");
                    return WARP_ERR_SIG;
                }
            }
        }
        json_free(revoked);
    }

    /* Get cert scope */
    json_t *cert_scope = json_get(cert, "scope");

    /* Download index.json and index.json.sig */
    char index_url[512];
    snprintf(index_url, sizeof(index_url), "%s/index.json", repo_url);

    char *index_json = warp_download_str(index_url);
    if (!index_json) {
        free(cert_json);
        json_free(cert);
        warp_err("Failed to download index.json from %s", index_url);
        return WARP_ERR_NET;
    }

    char index_sig_url[512];
    snprintf(index_sig_url, sizeof(index_sig_url), "%s/index.json.sig", repo_url);
    char *index_sig_b64 = warp_download_str(index_sig_url);
    if (!index_sig_b64) {
        free(cert_json);
        free(index_json);
        json_free(cert);
        warp_err("Failed to download index.json.sig from %s", index_sig_url);
        return WARP_ERR_NET;
    }

    /* Verify index signature */
    if (warp_verify_sig_with_key(index_json, index_sig_b64, repo_pub) != WARP_OK) {
        free(cert_json);
        free(index_json);
        free(index_sig_b64);
        json_free(cert);
        warp_err("Index signature verification failed");
        return WARP_ERR_SIG;
    }
    free(index_sig_b64);

    /* Parse index */
    json_t *index = json_parse(index_json);
    free(index_json);
    if (!index) {
        free(cert_json);
        json_free(cert);
        warp_err("Invalid JSON in index");
        return WARP_ERR_JSON;
    }

    json_t *packages = json_get(index, "packages");
    if (!packages || packages->type != JSON_OBJECT) {
        free(cert_json);
        json_free(cert);
        json_free(index);
        warp_err("Invalid index: missing packages object");
        return WARP_ERR_JSON;
    }

    /* Ensure cache directory exists */
    mkdirs(cache_dir, 0755);

    int downloaded = 0;
    int cached = 0;
    int skipped = 0;

    /* Iterate over packages (object with package name as key) */
    for (int i = 0; i < packages->v.arr.count; i++) {
        json_t *pkg = packages->v.arr.items[i];
        if (!pkg || pkg->type != JSON_OBJECT || !pkg->key) continue;

        const char *pkg_name = pkg->key;
        if (!pkg_name[0]) continue;

        /* Check if package is within scope */
        if (!scope_allows_package(cert_scope, pkg_name)) {
            skipped++;
            continue;
        }

        /* Get sha256 and url from package entry */
        const char *sha256 = json_str(pkg, "sha256", "");
        const char *url = json_str(pkg, "url", "");
        
        /* Check builds array if no top-level sha256/url */
        if (!sha256[0] || !url[0]) {
            json_t *builds = json_get(pkg, "builds");
            if (builds && builds->type == JSON_ARRAY && builds->v.arr.count > 0) {
                /* Use first build for simplicity (platform-specific matching could be added) */
                json_t *build = builds->v.arr.items[0];
                if (build && build->type == JSON_OBJECT) {
                    if (!sha256[0]) sha256 = json_str(build, "sha256", "");
                    if (!url[0]) url = json_str(build, "url", "");
                }
            }
        }

        if (!sha256[0] || !url[0]) {
            continue; /* No build info, skip */
        }

        /* Check if already cached */
        char cache_path[512];
        snprintf(cache_path, sizeof(cache_path), "%s/%s.warp", cache_dir, sha256);

        char computed_sha256[WARP_SHA256_HEX];
        if (path_exists(cache_path) && warp_sha256_file(cache_path, computed_sha256) == WARP_OK) {
            if (strcmp(computed_sha256, sha256) == 0) {
                cached++;
                continue;
            }
            /* Hash mismatch - remove corrupted file */
            remove(cache_path);
        }

        /* Download to temp file */
        char tmp_path[512];
        snprintf(tmp_path, sizeof(tmp_path), "%s/.tmp.%s.warp", cache_dir, sha256);

        warp_dl_opts_t opts = { .show_progress = 0 };
        if (warp_download(url, tmp_path, &opts) != WARP_OK) {
            /* Try to construct full URL if relative */
            char full_url[1024];
            if (url[0] == '/') {
                snprintf(full_url, sizeof(full_url), "%s%s", repo_url, url);
            } else {
                snprintf(full_url, sizeof(full_url), "%s/%s", repo_url, url);
            }
            if (warp_download(full_url, tmp_path, &opts) != WARP_OK) {
                warp_warn("Failed to download %s", pkg_name);
                remove(tmp_path);
                continue;
            }
        }

        /* Verify hash */
        if (warp_sha256_file(tmp_path, computed_sha256) != WARP_OK || strcmp(computed_sha256, sha256) != 0) {
            warp_warn("Hash mismatch for %s (expected %s, got %s)", pkg_name, sha256, computed_sha256);
            remove(tmp_path);
            continue;
        }

        /* Atomic rename */
        if (rename(tmp_path, cache_path) != 0) {
            warp_warn("Failed to move %s to cache", pkg_name);
            remove(tmp_path);
            continue;
        }

        downloaded++;
    }

    json_free(index);
    free(cert_json);
    json_free(cert);

    printf("synced: %d downloaded, %d cached, %d out-of-scope\n", downloaded, cached, skipped);
    return WARP_OK;
}

/* ── main command dispatcher ───────────────────────────────────── */

int cmd_node(int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr,
            "Usage: warp node <subcommand>\n"
            "Subcommands:\n"
            "  keygen     <out_prefix>                      Generate Ed25519 node keypair\n"
            "  sign-cert  --repo-key <file> --node-pubkey <hex|file> --node-id <id> --out <cert.json> [options]  Sign a node certificate\n"
            "  verify-cert <cert.json> --repo-pubkey <hex|file> [--sig <file>] [--revoked <file>] [--package <name>]  Verify a node certificate\n"
            "  revoke     --serial <u64> [--node-pubkey <hex>] --revoked <file> --repo-key <file> [--reason <text>]  Revoke a certificate\n"
            "  join       --node-key <file> --node-id <id> --repo <name> --out <join-req.json> [--scope <...>]  Create join request\n"
            "  approve    <join-req.json> --repo-key <file> --out <cert.json> [options]  Approve join request -> cert\n"
            "  renew      --cert <cert.json> --repo-key <file> [options]  Renew certificate\n"
            "  sync       --repo-url <url> --repo-pubkey <hex|file> --cert <cert.json> --dir <cache_dir> [--revoked <file>]  Sync packages\n");
        return WARP_ERR_ARGS;
    }

    if (strcmp(argv[0], "keygen") == 0) {
        return cmd_node_keygen(argc, argv);
    } else if (strcmp(argv[0], "sign-cert") == 0) {
        return cmd_node_sign_cert(argc, argv);
    } else if (strcmp(argv[0], "verify-cert") == 0) {
        return cmd_node_verify_cert(argc, argv);
    } else if (strcmp(argv[0], "revoke") == 0) {
        return cmd_node_revoke(argc, argv);
    } else if (strcmp(argv[0], "join") == 0) {
        return cmd_node_join(argc, argv);
    } else if (strcmp(argv[0], "approve") == 0) {
        return cmd_node_approve(argc, argv);
    } else if (strcmp(argv[0], "renew") == 0) {
        return cmd_node_renew(argc, argv);
    } else if (strcmp(argv[0], "sync") == 0) {
        return cmd_node_sync(argc, argv);
    } else {
        fprintf(stderr, "Unknown node subcommand: %s\n", argv[0]);
        return WARP_ERR_ARGS;
    }
}