#!/bin/sh
# 0.4.14: built-in `warp repo init` and `warp publish --notes`.
# A repository is initialized in C (keys, repo.conf, signed index.json),
# packages are published with optional release notes, the index_version
# increments monotonically, and the client shows the notes in `warp info`.
# Isolated store, local repo, no GNU-only tools (portable to macOS).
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

# ── 1. warp repo init ───────────────────────────────────────────
"$W" repo init "$T/repo" --name testlab --url "file://$T/repo" >/dev/null
[ -f "$T/repo/repo.conf" ]       || fail "repo.conf not created"
[ -d "$T/repo/packages" ]        || fail "packages/ not created"
[ -d "$T/repo/deltas" ]          || fail "deltas/ not created"
[ -f "$T/repo/keys/repo.key" ]   || fail "keys/repo.key not created"
[ -f "$T/repo/keys/repo.pub" ]   || fail "keys/repo.pub not created"
[ -f "$T/repo/index.json" ]      || fail "index.json not created"
[ -f "$T/repo/index.json.sig" ]  || fail "index.json.sig not created"
# private key must be 0600
[ "$(stat -c %a "$T/repo/keys/repo.key" 2>/dev/null || stat -f %Lp "$T/repo/keys/repo.key")" = 600 ] \
    || fail "private key must be 0600"
PUBKEY="$(grep '^pubkey=' "$T/repo/repo.conf" | cut -d= -f2)"
[ -n "$PUBKEY" ] || fail "no pubkey in repo.conf"
"$W" verify "$T/repo/index.json" --pubkey "$PUBKEY" >/dev/null \
    || fail "initial index.json signature does not verify"
[ "$(grep -o '"index_version": [0-9]*' "$T/repo/index.json" | grep -o '[0-9]*')" = "1" ] \
    || fail "initial index_version must be 1"
ok "repo init: repo.conf, packages/, deltas/, keys/, signed index.json with index_version 1"

# ── helper: build a .warp package ───────────────────────────────
# mkpkg <name> <version> <description>
mkpkg() {
    rm -rf "$T/pkg"
    mkdir -p "$T/pkg/files/bin"
    printf '{"name": "%s", "version": "%s", "description": "%s", "license": "MIT", "install_bins": ["bin/%s"]}\n' \
        "$1" "$2" "$3" "$1" > "$T/pkg/manifest.json"
    printf '#!/bin/sh\necho "%s %s"\n' "$1" "$2" > "$T/pkg/files/bin/$1"
    chmod +x "$T/pkg/files/bin/$1"
    ( cd "$T" && "$W" pack "$T/pkg" >/dev/null )
    [ -f "$T/$1-$2-$TAG.warp" ] || fail "pack failed for $1 $2"
}

# ── 2. publish v1 with --notes ──────────────────────────────────
mkpkg testtool 1.0 "A test tool"
"$W" publish "$T/testtool-1.0-$TAG.warp" --repo "$T/repo" --notes "Initial 1.0 release" >/dev/null \
    || fail "publish v1 failed"
"$W" verify "$T/repo/index.json" --pubkey "$PUBKEY" >/dev/null \
    || fail "index.json.sig does not verify after v1 publish"
[ "$(grep -o '"index_version": [0-9]*' "$T/repo/index.json" | grep -o '[0-9]*')" = "2" ] \
    || fail "index_version must be 2 after first publish"
grep -q '"license": "MIT"' "$T/repo/index.json" \
    || fail "the license from the manifest was not written into the index"
grep -q '"release_notes": "Initial 1.0 release"' "$T/repo/index.json" \
    || fail "release_notes not stored for v1"
[ -f "$T/repo/packages/testtool-1.0-$TAG.warp" ] \
    || fail "archive not copied to packages/"
ok "publish v1: signature verifies, index_version 2, release_notes stored, archive in packages/"

# ── 3. publish v2 with --notes-file ─────────────────────────────
mkpkg testtool 2.0 "A test tool"
printf 'Fixed the flux capacitor\nNow with 100%% more cowbell\n' > "$T/notes.txt"
"$W" publish "$T/testtool-2.0-$TAG.warp" --repo "$T/repo" --notes-file "$T/notes.txt" >/dev/null \
    || fail "publish v2 failed"
"$W" verify "$T/repo/index.json" --pubkey "$PUBKEY" >/dev/null \
    || fail "index.json.sig does not verify after v2 publish"
[ "$(grep -o '"index_version": [0-9]*' "$T/repo/index.json" | grep -o '[0-9]*')" = "3" ] \
    || fail "index_version must be 3 after second publish"
grep -q 'Fixed the flux capacitor' "$T/repo/index.json" \
    || fail "v2 release notes not stored"
[ -f "$T/repo/packages/testtool-2.0-$TAG.warp" ] \
    || fail "v2 archive not copied to packages/"
ok "publish v2: signature verifies, index_version 3, notes-file stored, archive in packages/"

# ── 4. client parses the index and shows release notes ──────────
RP="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')"
python3 -m http.server "$RP" --bind 127.0.0.1 --directory "$T/repo" >"$T/http.log" 2>&1 &
HTTP=$!
n=0
until curl -s -o /dev/null "http://127.0.0.1:$RP/" 2>/dev/null; do
    n=$((n+1)); [ "$n" -gt 100 ] && fail "http server did not start"
    sleep 0.2
done

"$W" repo add testlab "http://127.0.0.1:$RP" --pubkey "$PUBKEY" >/dev/null
"$W" repo disable k1os >/dev/null 2>&1 || true
"$W" update >/dev/null 2>&1 || fail "warp update failed against the published repo"

info_out="$("$W" info testtool 2>&1 | plain)"
echo "$info_out" | grep -q "Release notes:" \
    || fail "warp info does not show 'Release notes:': $info_out"
echo "$info_out" | grep -q "Fixed the flux capacitor" \
    || fail "warp info does not show the v2 release notes text: $info_out"
echo "$info_out" | grep -q "2.0" \
    || fail "warp info does not show version 2.0: $info_out"
ok "client: warp info parses the published index and displays release notes"

lic_out="$("$W" license testtool 2>&1 | plain)"
echo "$lic_out" | grep -q "License (from the index)" \
    || fail "warp license does not read the published index: $lic_out"
echo "$lic_out" | grep -q "MIT" || fail "warp license shows no license: $lic_out"
echo "$info_out" | grep -q "License:.*MIT" \
    || fail "warp info does not show the license: $info_out"
ok "client: warp license and warp info show the license the publisher stated"

# ── 5. changelog: the notes of the versions the index lists ─────
# warp publish replaces the latest entry, so after two publishes the index holds 2.0 only
log_out="$("$W" changelog testtool 2>&1 | plain)"
echo "$log_out" | grep -q "Fixed the flux capacitor" || fail "changelog lacks the v2 notes: $log_out"
echo "$log_out" | grep -q "Now with 100% more cowbell" || fail "changelog lacks the second line of the notes: $log_out"
echo "$log_out" | grep -q "Initial 1.0 release" && fail "changelog shows a version the index no longer lists: $log_out"
echo "$log_out" | grep -q "latest" || fail "changelog does not mark the latest version: $log_out"
log_out="$("$W" changelog testtool@9.9 2>&1 | plain)"; rc=$?
[ "$rc" -eq 0 ] && echo "$log_out" | grep -q "carries no release notes for that version" || fail "changelog of a missing version: $log_out"
"$W" changelog nosuchpackage >"$T/out" 2>&1 && fail "changelog of an unknown package must fail"
ok "changelog: the listed version with all its lines, latest marked, missing version and unknown package reported"

# ── 5. negative checks ──────────────────────────────────────────
"$W" publish "$T/nonexistent.warp" --repo "$T/repo" >/dev/null 2>&1 \
    && fail "publish of a missing archive must fail"
ok "negative: missing archive refused"

"$W" publish "$T/testtool-2.0-$TAG.warp" --repo "$T" >/dev/null 2>&1 \
    && fail "publish into a non-repo directory must fail"
ok "negative: non-repo directory refused"

"$W" publish "$T/testtool-2.0-$TAG.warp" >/dev/null 2>&1 \
    && fail "publish without --repo must fail"
ok "negative: missing --repo refused"

echo "PASS: repo-publish"
