#!/bin/sh
# Optional components of a package: "components" in the manifest, --with / --without,
# the choice kept across an upgrade, and nothing dangling when a left-out component
# covers a file of install_bins. Isolated store, local repo.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$HERE/.."
T="$(mktemp -d)"
RP=18787
HTTP=""
cleanup() { [ -n "$HTTP" ] && kill "$HTTP" 2>/dev/null || true; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok: $*"; }
plain() { sed 's/\x1b\[[0-9;]*m//g'; }
if command -v ss >/dev/null && ss -ltn | grep -q ":$RP "; then fail "port $RP busy"; fi

mkdir -p "$T/build" "$T/root/usr/local/bin"
cp -r "$ROOT/src" "$ROOT/Makefile" "$T/build/"
rm -f "$T/build/src/"*.o "$T/build/warp"
( cd "$T/build" && make -s CFLAGS="-O2 -std=c11 -D_GNU_SOURCE -w" >/dev/null )
W="$T/build/warp"; [ -x "$W" ] || fail "build"
R="--root $T/root"
export WARP_NO_P2P=1
TAG="$($W $R archive-tag)"

mkdir -p "$T/repo"
mk() {   # version
    v="$1"; d="$T/pk-$v"; rm -rf "$d"
    mkdir -p "$d/files/bin" "$d/files/extra" "$d/files/share/doc/tool"
    printf '#!/bin/sh\necho "tool %s"\n' "$v" > "$d/files/bin/toolc"
    printf '#!/bin/sh\necho "extra %s"\n' "$v" > "$d/files/extra/toolx"
    printf 'readme %s\n' "$v" > "$d/files/share/doc/tool/README"
    chmod +x "$d/files/bin/toolc" "$d/files/extra/toolx"
    # "extra" is off unless asked for and covers a file that install_bins names;
    # "docs" is on unless left out
    cat > "$d/manifest.json" <<EOF
{"name": "tool", "version": "$v", "install_bins": ["bin/toolc", "extra/toolx"],
 "components": [{"name": "extra", "paths": ["extra"], "default": false},
                {"name": "docs", "paths": ["share/doc"], "default": true}]}
EOF
    tar -C "$d" -cf - manifest.json files | gzip -n > "$T/repo/tool-$v-$TAG.warp"
}
index() {
    python3 "$ROOT/tools/make-index.py" "$T/repo" --base-url "http://127.0.0.1:$RP" --key "$T/priv.hex" --warp "$W" --keep-old-versions --no-deltas >/dev/null
}
mk 1.0
$W $R keygen "$T/priv.hex" "$T/pub.hex" >/dev/null
index
python3 -m http.server "$RP" --bind 127.0.0.1 --directory "$T/repo" >"$T/http.log" 2>&1 & HTTP=$!
until curl -s -o /dev/null "http://127.0.0.1:$RP/index.json"; do sleep 0.1; done
$W $R repo add lab "http://127.0.0.1:$RP" --pubkey "$(tr -d '\n' < "$T/pub.hex")" >/dev/null
$W $R repo disable k1os >/dev/null 2>&1 || true
$W $R update >/dev/null || fail "update"
A="$T/root/var/lib/warp/active/tool"

# 1. the defaults: extra stays out, docs go in, nothing dangles in bin
$W $R install tool >/dev/null 2>&1 || fail "install"
[ -x "$A/files/bin/toolc" ] || fail "bin/toolc missing"
[ -e "$A/files/extra/toolx" ] && fail "extra was unpacked although it is off by default"
[ -f "$A/files/share/doc/tool/README" ] || fail "docs missing although they are on by default"
[ -z "$(find "$T/root" -name toolx 2>/dev/null | head -1)" ] || fail "a bin of a left-out component was linked (dangling)"
[ -n "$(find "$T/root" -name toolc 2>/dev/null | head -1)" ] || fail "bin/toolc was not linked"
$W $R info tool | plain | grep -q "Components: *extra (off), docs (on)" || fail "warp info components"
ok "defaults: extra out, docs in, no dangling bin; warp info lists the components"

# 2. an upgrade keeps the choice, a new version arrives
mk 2.0
index
$W $R upgrade tool >/dev/null 2>&1 || fail "upgrade"
[ "$(cat "$A/files/share/doc/tool/README")" = "readme 2.0" ] || fail "not upgraded to 2.0"
[ -e "$A/files/extra/toolx" ] && fail "upgrade unpacked extra although it was left out before"
ok "upgrade to 2.0 kept the component choice"

# 3. the installed version again, with a component added
$W $R install tool --with extra >/dev/null 2>&1 || fail "reinstall --with extra"
[ -x "$A/files/extra/toolx" ] || fail "extra not unpacked after --with extra"
[ -n "$(find "$T/root" -name toolx 2>/dev/null | head -1)" ] || fail "bin of the added component not linked"
$W $R info tool | plain | grep -q "Components: *extra (on), docs (on)" || fail "info after --with"
ok "warp install tool --with extra unpacks the installed version anew with it"

# 4. --without on a specific version, next to the other one
$W $R install tool@1.0 --without docs >/dev/null 2>&1 || fail "install 1.0 --without docs"
[ -f "$A/files/share/doc/tool/README" ] && fail "docs unpacked although --without docs"
[ -e "$A/files/extra/toolx" ] && fail "extra unpacked on a plain install of 1.0"
$W $R info tool | plain | grep -q "Components: *extra (off), docs (off)" || fail "info after --without"
ok "warp install tool@1.0 --without docs: that version with docs left out"

# 5. an explicit --with wins over the remembered choice
$W $R install tool@2.0 >/dev/null 2>&1 || fail "install 2.0 again"
$W $R info tool | plain | grep -q "extra (on)" || fail "the choice of the stored 2.0 was not kept"
ok "a stored version keeps its own component set"

# 6. an unknown component is refused before anything is unpacked
$W $R install tool --with nope >"$T/out" 2>&1 && fail "unknown component accepted"
plain < "$T/out" | grep -q "has no component 'nope' (it has: extra, docs)" || fail "unknown component message: $(plain < "$T/out")"
$W $R install tool --with >"$T/out" 2>&1 && fail "--without a value accepted"
ok "an unknown or empty component name is an error that names the real ones"

# 7. a package without components is untouched by the flags of another package
mkdir -p "$T/p/plain/files/bin"
printf '{"name": "plain", "version": "1.0", "install_bins": ["bin/plainc"]}\n' > "$T/p/plain/manifest.json"
printf '#!/bin/sh\necho plain\n' > "$T/p/plain/files/bin/plainc"; chmod +x "$T/p/plain/files/bin/plainc"
tar -C "$T/p/plain" -cf - manifest.json files | gzip -n > "$T/repo/plain-1.0-$TAG.warp"
index
$W $R update >/dev/null 2>&1 || true
$W $R install plain >/dev/null 2>&1 || fail "install plain"
$W $R info plain | plain | grep -q "Components:" && fail "a package without components shows a Components line"
ok "a package without components installs as before and shows no Components line"

echo "components: all checks passed"
