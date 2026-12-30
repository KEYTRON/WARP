#!/bin/sh
# Split keys (0.4.16): the key clients pin is the offline root key, and it signs
# only keys.json — a short document naming the index key that signs index.json
# (and an optional online key for node and tracker metadata). Publishing needs
# nothing but index.key, so the root key never sits on the serving host; when an
# index key leaks, `warp repo rotate-index-key` replaces it with keys_version + 1.
# The client checks the whole chain — root -> keys.json -> index.json — and
# refuses a forged, expired or rolled-back delegation document, while a
# single-key repository keeps verifying directly against the pinned key.
# Isolated store, local repo, no GNU-only tools (portable to macOS and Termux).
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$HERE/.."
T="$(mktemp -d)"
HTTP=""
cleanup() { [ -n "$HTTP" ] && kill "$HTTP" 2>/dev/null || true; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok: $*"; }
plain() { sed 's/\033\[[0-9;]*m//g'; }
jget() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$1" "$2"; }

mkdir -p "$T/build" "$T/store"
cp -r "$ROOT/src" "$ROOT/Makefile" "$T/build/"
rm -f "$T/build/src/"*.o "$T/build/warp"
( cd "$T/build" && make -s CFLAGS="-O2 -std=c11 -D_GNU_SOURCE -w -DWARP_STORE_DIR='\"$T/store\"'" >/dev/null )
W="$T/build/warp"; [ -x "$W" ] || fail "build"
TAG="$("$W" archive-tag)"

RP="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')"
BASE="http://127.0.0.1:$RP"

# ── 1. warp repo init --split-keys ──────────────────────────────
"$W" repo init "$T/repo" --split-keys --name splitlab --url "$BASE/repo" >/dev/null \
    || fail "repo init --split-keys failed"

for f in keys/root.key keys/root.pub keys/index.key keys/index.pub \
         keys/online.key keys/online.pub keys.json keys.json.sig \
         index.json index.json.sig repo.conf; do
    [ -f "$T/repo/$f" ] || fail "repo init --split-keys did not create $f"
done
# every private key is 0600
for k in root index online; do
    mode="$(stat -c %a "$T/repo/keys/$k.key" 2>/dev/null || stat -f %Lp "$T/repo/keys/$k.key")"
    [ "$mode" = "600" ] || fail "keys/$k.key must be 0600, got $mode"
done

ROOTPUB="$("$W" pubkey "$T/repo/keys/root.key")"
INDEXPUB="$("$W" pubkey "$T/repo/keys/index.key")"
ONLINEPUB="$("$W" pubkey "$T/repo/keys/online.key")"
[ "${#ROOTPUB}" -eq 64 ] || fail "root public key is not 64 hex characters"

grep -q '^split_keys=1$'                     "$T/repo/repo.conf" || fail "repo.conf has no split_keys=1"
grep -q "^root_pubkey=$ROOTPUB$"             "$T/repo/repo.conf" || fail "repo.conf root_pubkey is wrong"
grep -q "^index_pubkey=$INDEXPUB$"           "$T/repo/repo.conf" || fail "repo.conf index_pubkey is wrong"
grep -q "^online_pubkey=$ONLINEPUB$"         "$T/repo/repo.conf" || fail "repo.conf online_pubkey is wrong"
grep -q "^key=$T/repo/keys/index.key$"       "$T/repo/repo.conf" || fail "repo.conf key= is not the index key"
grep -q '^pubkey='"$ROOTPUB"'$'              "$T/repo/repo.conf" || fail "repo.conf pubkey must be the root key"

[ "$(jget "$T/repo/keys.json" schema)" = "1" ]           || fail "keys.json schema must be 1"
[ "$(jget "$T/repo/keys.json" keys_version)" = "1" ]     || fail "keys.json keys_version must be 1"
[ "$(jget "$T/repo/keys.json" index_pubkey)" = "$INDEXPUB" ]   || fail "keys.json index_pubkey is wrong"
[ "$(jget "$T/repo/keys.json" online_pubkey)" = "$ONLINEPUB" ] || fail "keys.json online_pubkey is wrong"
now="$(python3 -c 'import time; print(int(time.time()))')"
[ "$(jget "$T/repo/keys.json" expires)" -gt "$now" ]     || fail "keys.json expires must be in the future"

# the root key signs the delegation document, the index key signs the index
"$W" verify "$T/repo/keys.json"  --pubkey "$ROOTPUB"  >/dev/null || fail "keys.json is not signed by the root key"
"$W" verify "$T/repo/index.json" --pubkey "$INDEXPUB" >/dev/null || fail "index.json is not signed by the index key"
if "$W" verify "$T/repo/index.json" --pubkey "$ROOTPUB" >/dev/null 2>&1; then
    fail "index.json must not be signed by the root key in split-key mode"
fi
[ "$(jget "$T/repo/index.json" index_version)" = "1" ] || fail "initial index_version must be 1"
ok "repo init --split-keys: three 0600 keypairs, root-signed keys.json, index-signed index.json"

# ── helper: build a .warp package ───────────────────────────────
# mkpkg <name> <version> <description>
mkpkg() {
    rm -rf "$T/pkg"
    mkdir -p "$T/pkg/files/bin"
    printf '{"name": "%s", "version": "%s", "description": "%s", "install_bins": ["bin/%s"]}\n' \
        "$1" "$2" "$3" "$1" > "$T/pkg/manifest.json"
    printf '#!/bin/sh\necho "%s %s"\n' "$1" "$2" > "$T/pkg/files/bin/$1"
    chmod +x "$T/pkg/files/bin/$1"
    ( cd "$T" && "$W" pack "$T/pkg" >/dev/null )
    [ -f "$T/$1-$2-$TAG.warp" ] || fail "pack failed for $1 $2"
}

# ── 2. publish with index.key only: root.key goes offline ───────
mv "$T/repo/keys/root.key" "$T/root.key.offline"
mkpkg testtool 1.0 "A test tool"
"$W" publish "$T/testtool-1.0-$TAG.warp" --repo "$T/repo" --notes "1.0, signed by the index key" >/dev/null \
    || fail "publish without the root key failed"
[ ! -f "$T/repo/keys/root.key" ] || fail "the root key came back: publish must not need it"
"$W" verify "$T/repo/index.json" --pubkey "$INDEXPUB" >/dev/null \
    || fail "index.json.sig does not verify with the index key after publishing"
grep -q '"testtool"' "$T/repo/index.json" || fail "the package is not in the index"
ok "publish v1 with index.key alone, while root.key is off the host"

# ── 3. client pinned to the root key only ──────────────────────
serve() {
    python3 -m http.server "$RP" --bind 127.0.0.1 --directory "$T" >"$T/http.log" 2>&1 &
    HTTP=$!
    n=0
    until curl -s -o /dev/null "$BASE/" 2>/dev/null; do
        n=$((n+1)); [ "$n" -gt 100 ] && fail "http server did not start"
        sleep 0.2
    done
}
serve
"$W" repo add splitlab "$BASE/repo" --pubkey "$ROOTPUB" >/dev/null || fail "repo add with the root key failed"
"$W" repo disable k1os >/dev/null 2>&1 || true

"$W" update >"$T/out.txt" 2>&1 || fail "update through the root -> keys.json -> index.json chain failed: $(plain < "$T/out.txt")"
[ "$(cat "$T/store/repos/splitlab/keys_version")" = "1" ] || fail "the client did not remember keys_version 1"
[ -f "$T/store/repos/splitlab/keys.json" ] || fail "keys.json was not cached next to the index"
out="$("$W" info testtool 2>&1 | plain)"
echo "$out" | grep -q "Latest:.*1.0" || fail "warp info does not show package v1: $out"
ok "client pinned only to the root key verifies the chain and sees v1"

# ── 4. rotate the index key, then publish v2 ───────────────────
mv "$T/root.key.offline" "$T/repo/keys/root.key"
cp "$T/repo/keys/index.key" "$T/old-index.key"          # the key that is about to be revoked
cp "$T/repo/keys.json"     "$T/keys-v1.json"            # for the rollback test below
cp "$T/repo/keys.json.sig" "$T/keys-v1.json.sig"

"$W" repo rotate-index-key "$T/repo" --root-key "$T/repo/keys/root.key" >/dev/null \
    || fail "rotate-index-key failed"
NEWPUB="$("$W" pubkey "$T/repo/keys/index.key")"
cmp -s "$T/old-index.key" "$T/repo/keys/index.key" && fail "rotation did not change the index key"
[ "$(jget "$T/repo/keys.json" keys_version)" = "2" ] || fail "keys_version must be 2 after one rotation"
[ "$(jget "$T/repo/keys.json" index_pubkey)" = "$NEWPUB" ] || fail "keys.json still names the old index key"
grep -q "^index_pubkey=$NEWPUB$" "$T/repo/repo.conf" || fail "repo.conf still names the old index key"
"$W" verify "$T/repo/keys.json"  --pubkey "$ROOTPUB" >/dev/null || fail "the rotated keys.json is not root-signed"
"$W" verify "$T/repo/index.json" --pubkey "$NEWPUB"  >/dev/null || fail "the index was not re-signed by the new key"

# the offline root key is not needed to publish with the new index key
mv "$T/repo/keys/root.key" "$T/root.key.offline"
mkpkg testtool 2.0 "A test tool"
"$W" publish "$T/testtool-2.0-$TAG.warp" --repo "$T/repo" --notes "2.0, new index key" >/dev/null \
    || fail "publish after rotation failed"
"$W" verify "$T/repo/index.json" --pubkey "$NEWPUB" >/dev/null \
    || fail "index.json.sig does not verify with the rotated index key"
mv "$T/root.key.offline" "$T/repo/keys/root.key"

"$W" update >"$T/out.txt" 2>&1 || fail "update with the rotated key failed: $(plain < "$T/out.txt")"
[ "$(cat "$T/store/repos/splitlab/keys_version")" = "2" ] || fail "the client did not accept keys_version 2"
out="$("$W" info testtool 2>&1 | plain)"
echo "$out" | grep -q "Latest:.*2.0" || fail "warp info does not show package v2: $out"
ok "rotated index key (keys_version 2) accepted; v2 published and seen"

cp "$T/store/repos/splitlab/index.json" "$T/cached-good.json"

# ── 5. negative tests: all must be refused ─────────────────────
refused() {  # refused <what> <text the error must contain>
    if "$W" update >"$T/out.txt" 2>&1; then
        fail "a $1 keys.json must be refused"
    fi
    out="$(plain < "$T/out.txt")"
    echo "$out" | grep -q "$2" || fail "no clear error about a $1 keys.json: $out"
    cmp -s "$T/store/repos/splitlab/index.json" "$T/cached-good.json" \
        || fail "a $1 keys.json replaced the cached index"
}

# 5a. tampered keys.json: one hex digit changed, the old signature left in place
python3 - "$T/repo/keys.json" <<'PY'
import json, sys
path = sys.argv[1]
doc  = json.load(open(path))
key  = doc["index_pubkey"]
doc["index_pubkey"] = ("0" if key[0] != "0" else "1") + key[1:]
json.dump(doc, open(path, "w"), indent=2)
PY
refused "tampered" "keys.json signature does not verify"
ok "negative: a tampered keys.json is refused"

# 5b. rolled-back keys.json: the valid keys_version 1 comes back after 2 was seen
cp "$T/keys-v1.json"     "$T/repo/keys.json"
cp "$T/keys-v1.json.sig" "$T/repo/keys.json.sig"
refused "rolled-back" "key rollback refused"
[ "$(cat "$T/store/repos/splitlab/keys_version")" = "2" ] || fail "a rollback overwrote the seen keys_version"
ok "negative: a validly signed keys_version 1 after 2 is refused"

# 5c. expired keys.json, correctly signed by the root key
rm -f "$T/repo/keys.json.sig"
cat > "$T/repo/keys.json" <<EOF
{
  "schema": 1,
  "keys_version": 3,
  "expires": 1600000000,
  "index_pubkey": "$NEWPUB",
  "online_pubkey": "$ONLINEPUB"
}
EOF
"$W" sign "$T/repo/keys.json" "$T/repo/keys/root.key" >/dev/null
"$W" verify "$T/repo/keys.json" --pubkey "$ROOTPUB" >/dev/null || fail "the expired keys.json should still verify"
refused "expired" "keys.json expired"
ok "negative: an expired keys.json is refused although the root key signed it"

# 5d. index.json signed by the index key that rotation revoked
"$W" repo rotate-index-key "$T/repo" --root-key "$T/repo/keys/root.key" >/dev/null \
    || fail "the second rotation failed"
NEWPUB2="$("$W" pubkey "$T/repo/keys/index.key")"
[ "$NEWPUB2" != "$NEWPUB" ] || fail "the second rotation reused the key"
cp "$T/repo/index.json.sig" "$T/sig-good.sig"                  # what the new key signed
"$W" sign "$T/repo/index.json" "$T/old-index.key" >/dev/null   # the revoked key signs the same index
refused "revoked" "does not verify against the index key in keys.json"
ok "negative: an index signed by the revoked index key is refused"

# and the repository still works once the signature of the current key is back
cp "$T/sig-good.sig" "$T/repo/index.json.sig"
"$W" update >"$T/out.txt" 2>&1 || fail "the valid pair was refused after the negative tests: $(plain < "$T/out.txt")"
ok "the valid chain still verifies after every negative test"

# ── 6. single-key repositories keep working unchanged ───────────
"$W" repo init "$T/single" --name singlekey --url "$BASE/single" >/dev/null \
    || fail "single-key repo init failed"
[ ! -f "$T/single/keys.json" ] || fail "a single-key repo must not get a keys.json"
SINGLEPUB="$(grep '^pubkey=' "$T/single/repo.conf" | cut -d= -f2)"
mkpkg singlepkg 1.0 "A single-key package"
"$W" publish "$T/singlepkg-1.0-$TAG.warp" --repo "$T/single" >/dev/null \
    || fail "publish into the single-key repo failed"
"$W" repo add singlekey "$BASE/single" --pubkey "$SINGLEPUB" >/dev/null \
    || fail "repo add for the single-key repo failed"
"$W" update >"$T/out.txt" 2>&1 || fail "update with a single-key repo failed: $(plain < "$T/out.txt")"
[ ! -f "$T/store/repos/singlekey/keys.json" ] \
    || fail "a single-key repo must verify directly, without fetching keys.json"
out="$("$W" info singlepkg 2>&1 | plain)"
echo "$out" | grep -q "Latest:.*1.0" || fail "the single-key repository is not visible: $out"
ok "single-key repository still verifies directly against the pinned key"

echo "PASS: split-keys"
