#!/bin/sh
# 0.4.17: the declarative system manifest - `warp export` and `warp apply`.
# Isolated root (--root), a local signed repo over python3 -m http.server,
# no GNU-only tools: the same script runs on Linux, Alpine/musl, macOS and Termux.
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

mkdir -p "$T/build"
cp -r "$ROOT/src" "$ROOT/Makefile" "$T/build/"
rm -f "$T/build/src/"*.o "$T/build/warp"
( cd "$T/build" && make -s CFLAGS="-O1 -std=c11 -D_GNU_SOURCE -w" >/dev/null )
W="$T/build/warp"; [ -x "$W" ] || fail "build"
TAG="$("$W" archive-tag)"
R="$T/root"

# ── 1. a local signed repository with four packages ────────────
"$W" repo init "$T/repo" --name testlab --url "file://$T/repo" >/dev/null
PUBKEY="$(grep '^pubkey=' "$T/repo/repo.conf" | cut -d= -f2)"
[ -n "$PUBKEY" ] || fail "no pubkey in repo.conf"

mkpkg() {
    rm -rf "$T/pkg"
    mkdir -p "$T/pkg/files/bin"
    printf '{"name": "%s", "version": "%s", "description": "%s", "license": "MIT", "install_bins": ["bin/%s"]}\n' \
        "$1" "$2" "$3" "$1" > "$T/pkg/manifest.json"
    printf '#!/bin/sh\necho "%s %s"\n' "$1" "$2" > "$T/pkg/files/bin/$1"
    chmod +x "$T/pkg/files/bin/$1"
    ( cd "$T" && "$W" pack "$T/pkg" >/dev/null )
    [ -f "$T/$1-$2-$TAG.warp" ] || fail "pack failed for $1 $2"
    "$W" publish "$T/$1-$2-$TAG.warp" --repo "$T/repo" >/dev/null || fail "publish failed for $1 $2"
    # the client asks a mirror for the archive by its file name: keep it reachable
    # at the root of the served directory as well as in packages/.
    ln -sf "packages/$1-$2-$TAG.warp" "$T/repo/$1-$2-$TAG.warp"
}
mkpkg alpha 1.0.0 "Alpha"
mkpkg beta  1.0.0 "Beta"
mkpkg gamma 1.0.0 "Gamma"

RP="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')"
python3 -m http.server "$RP" --bind 127.0.0.1 --directory "$T/repo" >"$T/http.log" 2>&1 &
HTTP=$!
n=0
until curl -s -o /dev/null "http://127.0.0.1:$RP/" 2>/dev/null; do
    n=$((n+1)); [ "$n" -gt 100 ] && fail "http server did not start"
    sleep 0.2
done
ok "repo: alpha 1.0.0, beta 1.0.0, gamma 1.0.0 published, signed and served"

# ── helpers ─────────────────────────────────────────────────────
w() { "$W" --root "$R" "$@"; }
ver_of()   { w list 2>/dev/null | plain | awk -v n="$1" '$1 == n { print $2 }'; }
has()      { [ -n "$(ver_of "$1")" ]; }
is_pinned(){ w list 2>/dev/null | plain | awk -v n="$1" '$1 == n { print ($0 ~ /\[pinned\]/) ? "yes" : "no" }'; }

# ── 2. install, pin ─────────────────────────────────────────────
w repo add testlab "http://127.0.0.1:$RP" --pubkey "$PUBKEY" >/dev/null
w repo disable k1os >/dev/null 2>&1 || true
w update >/dev/null 2>&1 || fail "warp update failed against the local repo"

w install alpha@1.0.0 >/dev/null 2>&1 || fail "install alpha@1.0.0"
w pin alpha >/dev/null 2>&1 || fail "pin alpha"
w install beta@1.0.0 >/dev/null 2>&1 || fail "install beta@1.0.0"
[ "$(ver_of alpha)" = "1.0.0" ] || fail "alpha is not 1.0.0"
[ "$(is_pinned alpha)" = "yes" ] || fail "alpha is not pinned"
[ "$(ver_of beta)" = "1.0.0" ] || fail "beta is not 1.0.0"
ok "installed alpha@1.0.0 (pinned) and beta@1.0.0"

# ── 3. export ───────────────────────────────────────────────────
w export "$T/system.yaml" >/dev/null || fail "export to a file failed"
grep -q '^schema: 1' "$T/system.yaml"   || fail "export: no schema: 1"
grep -q '^packages:' "$T/system.yaml"   || fail "export: no packages: section"
grep -q 'name: alpha' "$T/system.yaml"  || fail "export: no alpha"
grep -q 'name: beta' "$T/system.yaml"   || fail "export: no beta"
grep -q 'version: 1.0.0' "$T/system.yaml" || fail "export: no version 1.0.0"
grep -q 'pin: true' "$T/system.yaml"    || fail "export: alpha's pin is not true"
w export | grep -q '^schema: 1' || fail "export to stdout failed"
ok "export writes a valid system.yaml (file and stdout)"

# ── 4. drift: beta gone, alpha moved and unpinned ───────────────
# publish keeps only the latest entry of a package, so the newer alpha goes
# into the index now: 1.0.0 stays in the store for `apply` to switch back to.
mkpkg alpha 2.0.0 "Alpha"
w update >/dev/null 2>&1 || fail "warp update after publishing alpha 2.0.0"
w remove beta >/dev/null 2>&1 || fail "remove beta"
w unpin alpha >/dev/null 2>&1 || true
w install alpha@2.0.0 >/dev/null 2>&1 || fail "install alpha@2.0.0"
[ "$(ver_of alpha)" = "2.0.0" ] || fail "alpha did not move to 2.0.0"
if has beta; then fail "beta is still installed"; fi
ok "drift: beta removed, alpha at 2.0.0 and unpinned"

# ── 5. apply --dry-run changes nothing ──────────────────────────
dry="$(w apply "$T/system.yaml" --dry-run 2>&1)"
echo "$dry" | grep -q '+ install beta@1.0.0' || fail "dry-run does not plan beta: $dry"
echo "$dry" | grep -q '~ switch alpha 1.0.0' || fail "dry-run does not plan the switch: $dry"
echo "$dry" | grep -q '\* pin alpha'         || fail "dry-run does not plan the pin: $dry"
if has beta; then fail "dry-run installed beta"; fi
[ "$(ver_of alpha)" = "2.0.0" ] || fail "dry-run changed alpha"
[ "$(is_pinned alpha)" = "no" ] || fail "dry-run pinned alpha"
ok "apply --dry-run prints the plan and leaves the store alone"

# ── 6. apply ────────────────────────────────────────────────────
w apply "$T/system.yaml" >"$T/apply.out" 2>&1 || fail "apply failed: $(cat "$T/apply.out")"
[ "$(ver_of alpha)" = "1.0.0" ] || fail "alpha was not switched back to 1.0.0"
[ "$(is_pinned alpha)" = "yes" ] || fail "alpha was not pinned again"
[ "$(ver_of beta)" = "1.0.0" ] || fail "beta was not reinstalled"
grep -q '^applied: ' "$T/apply.out" || fail "apply prints no summary"
ok "apply: alpha back at 1.0.0 and pinned, beta 1.0.0 reinstalled"

dry="$(w apply "$T/system.yaml" --dry-run 2>&1)"
echo "$dry" | grep -q '= ok alpha' || fail "nothing planned for an unchanged alpha: $dry"
ok "apply --dry-run reports an unchanged system as '= ok'"

# ── 7. --prune ──────────────────────────────────────────────────
w install gamma@1.0.0 >/dev/null 2>&1 || fail "install gamma@1.0.0"
[ "$(ver_of gamma)" = "1.0.0" ] || fail "gamma is not 1.0.0"
w apply "$T/system.yaml" --prune >"$T/prune.out" 2>&1 || fail "apply --prune failed: $(cat "$T/prune.out")"
if has gamma; then fail "gamma was not pruned"; fi
[ "$(ver_of alpha)" = "1.0.0" ] || fail "prune touched alpha"
[ "$(ver_of beta)" = "1.0.0" ] || fail "prune touched beta"
ok "apply --prune removes gamma and keeps alpha and beta"

# ── 8. shorthand items and quoted values ────────────────────────
cat > "$T/short.yaml" <<'EOF'
# a manifest written by hand
schema: 1

packages:
  - gamma@1.0.0
  - name: "alpha"
    version: '1.0.0'
    pin: true
EOF
w apply "$T/short.yaml" --dry-run | grep -q '+ install gamma@1.0.0' \
    || fail "the shorthand '- gamma@1.0.0' was not understood"
w apply "$T/short.yaml" >/dev/null 2>&1 || fail "apply of the shorthand manifest failed"
[ "$(ver_of gamma)" = "1.0.0" ] || fail "the shorthand manifest did not install gamma@1.0.0"
ok "shorthand '- name@version', comments, blank lines and quotes are understood"

# ── 9. negative checks ──────────────────────────────────────────
if w apply "$T/nosuch.yaml" >/dev/null 2>&1; then fail "apply of a missing file must fail"; fi
printf 'schema: 1\n' > "$T/bad-nopackages.yaml"
if w apply "$T/bad-nopackages.yaml" >/dev/null 2>&1; then fail "a manifest without packages: must fail"; fi
printf 'schema: 2\npackages:\n  - alpha\n' > "$T/bad-schema.yaml"
if w apply "$T/bad-schema.yaml" >/dev/null 2>&1; then fail "schema: 2 must be refused"; fi
printf 'schema: 1\npackages:\n  - name alpha\n' > "$T/bad-syntax.yaml"
if w apply "$T/bad-syntax.yaml" >/dev/null 2>&1; then fail "a line without a colon must be refused"; fi
w apply "$T/bad-syntax.yaml" 2>&1 | grep -q 'bad-syntax.yaml:3' \
    || fail "the syntax error does not name the line"
printf 'schema: 1\npackages:\n  - name: alpha\n    bogus: 1\n' > "$T/bad-key.yaml"
if w apply "$T/bad-key.yaml" >/dev/null 2>&1; then fail "an unknown key must be refused"; fi
printf 'schema: 1\npackages:\n  - name: ""\n' > "$T/bad-name.yaml"
if w apply "$T/bad-name.yaml" >/dev/null 2>&1; then fail "an empty package name must be refused"; fi
ok "negative: missing file and malformed manifests fail with a line number"

echo "PASS: system-yaml"
