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

/* ── main command dispatcher ───────────────────────────────────── */

int cmd_node(int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr,
            "Usage: warp node <subcommand>\n"
            "Subcommands:\n"
            "  keygen     <out_prefix>                      Generate Ed25519 node keypair\n"
            "  sign-cert  --repo-key <file> --node-pubkey <hex|file> --node-id <id> --out <cert.json> [options]  Sign a node certificate\n"
            "  verify-cert <cert.json> --repo-pubkey <hex|file> [--sig <file>] [--revoked <file>] [--package <name>]  Verify a node certificate\n"
            "  revoke     --serial <u64> [--node-pubkey <hex>] --revoked <file> --repo-key <file> [--reason <text>]  Revoke a certificate\n");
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
    } else {
        fprintf(stderr, "Unknown node subcommand: %s\n", argv[0]);
        return WARP_ERR_ARGS;
    }
}