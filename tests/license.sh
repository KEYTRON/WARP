#!/bin/sh
# warp license: the license a package has before anything is downloaded (the
# signed index states it) and after installation (the full text shipped in
# share/doc/<name>/LICENSE). Isolated store, local repo.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$HERE/.."
T="$(mktemp -d)"
RP=18786
HTTP=""
cleanup() { [ -n "$HTTP" ] && kill "$HTTP" 2>/dev/null || true; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok: $*"; }
plain() { sed 's/\x1b\[[0-9;]*m//g'; }
if command -v ss >/dev/null && ss -ltn | grep -q ":$RP "; then fail "port $RP busy"; fi

mkdir -p "$T/build" "$T/store"
cp -r "$ROOT/src" "$ROOT/Makefile" "$T/build/"
rm -f "$T/build/src/"*.o "$T/build/warp"
( cd "$T/build" && make -s CFLAGS="-O2 -std=c11 -D_GNU_SOURCE -w -DWARP_STORE_DIR='\"$T/store\"'" >/dev/null )
W="$T/build/warp"; [ -x "$W" ] || fail "build"
export WARP_NO_P2P=1
TAG="$("$W" archive-tag)"

mkdir -p "$T/repo"
mk() {   # name version license-file-or-empty [no license field]
    n="$1"; v="$2"; lic="$3"; field="$4"
    d="$T/pk-$n-$v"; mkdir -p "$d/files/bin" "$d/files/share/doc/$n"
    if [ -n "$field" ]; then
        printf '{"name": "%s", "version": "%s", "license": "%s", "install_bins": ["bin/warplic%s"]}\n' "$n" "$v" "$field" "$n" > "$d/manifest.json"
    else
        printf '{"name": "%s", "version": "%s", "install_bins": ["bin/warplic%s"]}\n' "$n" "$v" "$n" > "$d/manifest.json"
    fi
    printf '#!/bin/sh\necho "%s %s"\n' "$n" "$v" > "$d/files/bin/warplic$n"; chmod +x "$d/files/bin/warplic$n"
    if [ -n "$lic" ]; then printf "%s\n" "$lic" > "$d/files/share/doc/$n/LICENSE"; fi
    tar -C "$d" -cf - manifest.json files | gzip -n > "$T/repo/$n-$v-$TAG.warp"
}
# tool: two versions, a real license text in each, stated in the manifest
mk tool 1.0 "Tool License 1.0 (MIT): do anything, keep this notice." "MIT"
mk tool 2.0 "Tool License 2.0 (Apache-2.0): see NOTICE." "Apache-2.0"
# bare: no license field anywhere; text: license only in the file, not in the manifest
mk bare 1.0 "" ""
mk text 1.0 "Text-only license: the manifest says nothing." ""
"$W" keygen "$T/priv.hex" "$T/pub.hex" >/dev/null
printf '%s\n' '{"tool": {"release_notes": {"2.0": "Tool 2.0: Apache-2.0, faster", "1.0": "Tool 1.0: first release"}}, "text": {"release_notes": "Text 1.0: only the latest gets this"}}' > "$T/repo/descriptions.json"
python3 "$ROOT/tools/make-index.py" "$T/repo" --base-url "http://127.0.0.1:$RP" --key "$T/priv.hex" --warp "$W" --keep-old-versions --no-deltas >/dev/null
python3 - "$T/repo/index.json" <<'EOF'
import json, sys
idx = json.load(open(sys.argv[1])); p = idx["packages"]
assert p["tool"]["license"] == "Apache-2.0", p["tool"]
assert p["tool@1.0"]["license"] == "MIT", p["tool@1.0"]
assert "license" not in p["bare"], p["bare"]
assert "license" not in p["text"], p["text"]
assert p["tool"]["release_notes"] == "Tool 2.0: Apache-2.0, faster", p["tool"]
assert p["tool@1.0"]["release_notes"] == "Tool 1.0: first release", p["tool@1.0"]
assert p["text"]["release_notes"].startswith("Text 1.0"), p["text"]
print("ok: index carries release notes per version from descriptions.json")
print("ok: index carries the license per version, and nothing for a package without one")
EOF
python3 -m http.server "$RP" --bind 127.0.0.1 --directory "$T/repo" >"$T/http.log" 2>&1 & HTTP=$!
until curl -s -o /dev/null "http://127.0.0.1:$RP/index.json"; do sleep 0.1; done
"$W" repo add lab "http://127.0.0.1:$RP" --pubkey "$(tr -d '\n' < "$T/pub.hex")" >/dev/null
"$W" repo disable k1os >/dev/null 2>&1 || true
"$W" update >/dev/null || fail "update"

# 1. before installation: only the index is asked, nothing is downloaded
out="$("$W" license tool | plain)"
echo "$out" | grep -q "License (from the index)" || fail "no index header"
echo "$out" | grep -q "2.0 .*Apache-2.0.*(latest)" || fail "latest license missing: $out"
echo "$out" | grep -q "1.0 .*MIT" || fail "older version license missing: $out"
[ -z "$("$W" list | plain | grep '^ *tool ')" ] || fail "license installed something"
ok "before installation the license comes from the index, per version"
out="$("$W" license tool@1.0 | plain)"
echo "$out" | grep -q "1.0 .*MIT" && ! echo "$out" | grep -q "Apache" || fail "name@version filter: $out"
ok "name@version shows that version only"
"$W" license tool@9.9 >"$T/out" 2>&1 && rc=0 || rc=$?
out="$(plain < "$T/out")"
[ "$rc" -ne 0 ] && echo "$out" | grep -q "neither installed nor in the index" || fail "unknown version: $out (rc=$rc)"
ok "an unknown version is an error"

# 1b. changelog: every version the index lists, newest first, the latest marked
out="$("$W" changelog tool | plain)"
echo "$out" | grep -q "2.0 .*latest" || fail "changelog: latest not marked: $out"
v2="$(echo "$out" | grep -n 'Tool 2.0' | cut -d: -f1)"; v1="$(echo "$out" | grep -n 'Tool 1.0' | cut -d: -f1)"
[ -n "$v2" ] && [ -n "$v1" ] && [ "$v2" -lt "$v1" ] || fail "changelog is not newest first: $out"
out="$("$W" changelog tool@1.0 | plain)"
echo "$out" | grep -q "Tool 1.0: first release" && ! echo "$out" | grep -q "Tool 2.0" || fail "changelog name@version: $out"
"$W" changelog bare >"$T/out" 2>&1 || fail "changelog of a package without notes must succeed"
plain < "$T/out" | grep -q "carries no release notes" || fail "changelog without notes: $(plain < "$T/out")"
ok "changelog: versions newest first, name@version filters, a package without notes says so"

# 2. the index line in warp info
"$W" info tool | plain | grep -q "License:.*Apache-2.0.*(warp license tool)" || fail "warp info license line"
ok "warp info prints the license"

# 3. after installation: the full text of the active version
"$W" install tool >/dev/null 2>&1 || fail "install"
out="$("$W" license tool | plain)"
echo "$out" | grep -q "Tool License 2.0 (Apache-2.0): see NOTICE." || fail "installed text: $out"
echo "$out" | grep -q "Apache-2.0" || fail "index line next to the text"
ok "an installed package shows its full license text, then the index line"

# 4. an older installed version, addressed explicitly
"$W" install tool@1.0 >/dev/null 2>&1 || fail "install 1.0"
"$W" switch tool 1.0 >/dev/null 2>&1 || fail "switch"
out="$("$W" license tool@2.0 | plain)"
echo "$out" | grep -q "Tool License 2.0" || fail "text of a stored non-active version: $out"
out="$("$W" license tool | plain)"
echo "$out" | grep -q "Tool License 1.0" || fail "active version text: $out"
ok "name@version reads that stored version; without one the active version"

# 5. no license anywhere: a clear answer, not silence
"$W" license bare >"$T/out" 2>&1 && rc=0 || rc=$?
out="$(plain < "$T/out")"
[ "$rc" -ne 0 ] && echo "$out" | grep -q "states no license" || fail "bare: $out (rc=$rc)"
ok "a package with no license is reported as such"

# 6. the text without a manifest field: found once installed
"$W" license text >/dev/null 2>&1 && fail "text before install"
"$W" install text >/dev/null 2>&1 || fail "install text"
"$W" license text | plain | grep -q "Text-only license" || fail "text after install"
ok "a shipped text is found even when the index states nothing"

echo "license: all checks passed"
