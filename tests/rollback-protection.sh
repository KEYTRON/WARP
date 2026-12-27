#!/bin/sh
# Rollback protection (0.4.13): a signed index carries a monotonic
# index_version and an expires timestamp, both covered by the Ed25519
# signature. The client refuses an index older than the one it has already
# seen, and one that is past its expiry — and keeps the cached index and the
# remembered version untouched. Isolated store, local repo, no GNU-only tools.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$HERE/.."
T="$(mktemp -d)"
HTTP=""
cleanup() { [ -n "$HTTP" ] && kill "$HTTP" 2>/dev/null || true; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok: $*"; }
plain() { sed 's/\x1b\[[0-9;]*m//g'; }

mkdir -p "$T/build" "$T/store"
cp -r "$ROOT/src" "$ROOT/Makefile" "$T/build/"
rm -f "$T/build/src/"*.o "$T/build/warp"
( cd "$T/build" && make -s CFLAGS="-O2 -std=c11 -D_GNU_SOURCE -w -DWARP_STORE_DIR='\"$T/store\"'" >/dev/null )
W="$T/build/warp"; [ -x "$W" ] || fail "build"
TAG="$("$W" archive-tag)"

# one dummy package, enough for an index to be published
mkdir -p "$T/repo" "$T/pk/files/bin"
printf '{"name": "tool", "version": "1.0", "install_bins": ["bin/warptesttool"]}\n' > "$T/pk/manifest.json"
printf '#!/bin/sh\necho "tool 1.0"\n' > "$T/pk/files/bin/warptesttool"; chmod +x "$T/pk/files/bin/warptesttool"
tar -C "$T/pk" -cf - manifest.json files | gzip -n > "$T/repo/tool-1.0-$TAG.warp"
"$W" keygen "$T/priv.hex" "$T/pub.hex" >/dev/null

RP="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')"
serve() {
    python3 -m http.server "$RP" --bind 127.0.0.1 --directory "$T/repo" >"$T/http.log" 2>&1 &
    HTTP=$!
    n=0
    until curl -s -o /dev/null "http://127.0.0.1:$RP/"; do
        n=$((n+1)); [ "$n" -gt 100 ] && fail "http server did not start"
        sleep 0.2
    done
}
sign_index() {  # sign_index <index_version> [extra make-index args...]
    v="$1"; shift
    python3 "$ROOT/tools/make-index.py" "$T/repo" --base-url "http://127.0.0.1:$RP" \
        --key "$T/priv.hex" --warp "$W" --no-deltas --index-version "$v" "$@" >/dev/null
}
version_seen() { cat "$T/store/repos/lab/index_version" 2>/dev/null || echo 0; }

sign_index 1 --expires-days 30
serve
"$W" repo add lab "http://127.0.0.1:$RP" --pubkey "$(tr -d '\n' < "$T/pub.hex")" >/dev/null
"$W" repo disable k1os >/dev/null 2>&1 || true

# 1. index_version 1, valid for 30 days: accepted
"$W" update >/dev/null 2>&1 || fail "update with index_version 1 must succeed"
[ "$(version_seen)" = "1" ] || fail "expected last seen version 1, got $(version_seen)"
cp "$T/repo/index.json" "$T/index-v1.json"; cp "$T/repo/index.json.sig" "$T/index-v1.json.sig"
ok "index_version 1 with a future expiry is accepted"

# 2. index_version 2: accepted, and remembered
sign_index 2 --expires-days 30
"$W" update >/dev/null 2>&1 || fail "update with index_version 2 must succeed"
[ "$(version_seen)" = "2" ] || fail "expected last seen version 2, got $(version_seen)"
cp "$T/repo/index.json" "$T/index-v2.json"; cp "$T/repo/index.json.sig" "$T/index-v2.json.sig"
ok "index_version 2 is accepted and remembered"

# 3. the very same, correctly signed index_version 1 is served again: rollback
cp "$T/index-v1.json" "$T/repo/index.json"; cp "$T/index-v1.json.sig" "$T/repo/index.json.sig"
if "$W" update >"$T/out.txt" 2>&1; then fail "a rolled-back index_version 1 must be refused"; fi
out="$(plain < "$T/out.txt")"
echo "$out" | grep -q "rollback refused" || fail "no rollback message: $out"
[ "$(version_seen)" = "2" ] || fail "rollback overwrote the seen version: $(version_seen)"
cmp -s "$T/store/repos/lab/index.json" "$T/index-v2.json" || fail "the cached index was replaced by the rolled-back one"
ok "a validly signed older index is refused; cache and seen version stay at 2"

# 4. a newer index that is already expired: refused
sign_index 3 --expires-unix 1600000000
if "$W" update >"$T/out.txt" 2>&1; then fail "an expired index_version 3 must be refused"; fi
out="$(plain < "$T/out.txt")"
echo "$out" | grep -q "expired" || fail "no expiry message: $out"
[ "$(version_seen)" = "2" ] || fail "an expired index changed the seen version: $(version_seen)"
cmp -s "$T/store/repos/lab/index.json" "$T/index-v2.json" || fail "an expired index replaced the cache"
ok "an expired index is refused and nothing is cached"

# 5. the untouched cache still works
"$W" search tool 2>&1 | plain | grep -q "tool" || fail "the cached index should still be usable"
ok "the cached index survives a refused refresh"

echo "PASS: rollback-protection"
