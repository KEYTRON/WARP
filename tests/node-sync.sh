#!/bin/sh
# warp node join/approve/renew/sync test suite
# 100% POSIX sh + Linux + Alpine musl + macOS + Termux compatible
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$HERE/.."
W="${WARP:-$ROOT/warp}"
T="$(mktemp -d)"
HTTP=""
cleanup() { [ -n "$HTTP" ] && kill "$HTTP" 2>/dev/null || true; rm -rf "$T"; }
trap cleanup EXIT INT TERM
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok: $*"; }
plain() { sed 's/\x1b\[[0-9;]*m//g'; }

cd "$T"

echo "Test 1: Generate repo keypair (via repo init) and node keypair"
# Create the SAME repo for both node certs and package publishing
mkdir -p "$T/repo"
"$W" repo init "$T/repo" --name testlab --url "file://$T/repo" >/dev/null
REPO_KEY="$(grep '^key=' "$T/repo/repo.conf" | cut -d= -f2)"
repo_pub="$(grep '^pubkey=' "$T/repo/repo.conf" | cut -d= -f2)"
cp "$REPO_KEY" repo.priv
echo "$repo_pub" > repo.pub
"$W" node keygen node >/dev/null
node_pub="$(cat node.pub)"
ok "keypairs generated"

echo "Test 2: Mutual join - warp node join creates join request and .sig"
"$W" node join \
    --node-key node.priv \
    --node-id node-eu-1 \
    --repo k1os \
    --out join-req.json \
    --scope "alpha,beta" >/dev/null
[ -f join-req.json ] || fail "join-req.json not created"
[ -f join-req.json.sig ] || fail "join-req.json.sig not created"
ok "join request and signature created"

# Verify join request content
join_json="$(cat join-req.json)"
echo "$join_json" | grep -q '"schema":1' || fail "join schema not 1"
echo "$join_json" | grep -q '"node_id":"node-eu-1"' || fail "node_id missing"
echo "$join_json" | grep -q '"requested_scope"' || fail "requested_scope missing"
ok "join request has correct structure"

echo "Test 3: Verify tampered join request is refused by approve"
cp join-req.json join-req-tampered.json
sed -i 's/node-eu-1/node-eu-2/' join-req-tampered.json 2>/dev/null || \
    sed -i '' 's/node-eu-1/node-eu-2/' join-req-tampered.json 2>/dev/null || \
    fail "sed failed"
"$W" node approve join-req-tampered.json \
    --repo-key repo.priv \
    --out cert-tampered.json >/dev/null 2>&1 && \
    fail "tampered join request should have been refused"
ok "tampered join request correctly refused"

echo "Test 4: Genuine join request approved with --scope override"
"$W" node approve join-req.json \
    --repo-key repo.priv \
    --out cert.json \
    --scope "alpha" >/dev/null
[ -f cert.json ] || fail "cert.json not created"
[ -f cert.json.sig ] || fail "cert.json.sig not created"
ok "genuine join request approved with scope override"

echo "Test 5: Resulting cert verifies with warp node verify-cert"
"$W" node verify-cert cert.json --repo-pubkey "$repo_pub" >/dev/null
ok "certificate verifies correctly"

echo "Test 6: Verify cert scope is alpha (not beta)"
"$W" node verify-cert cert.json --repo-pubkey "$repo_pub" --package alpha >/dev/null
ok "verify-cert --package alpha OK"
"$W" node verify-cert cert.json --repo-pubkey "$repo_pub" --package beta >/dev/null 2>&1 && \
    fail "verify-cert with beta (out of scope) should have been refused"
ok "verify-cert --package beta correctly refused (out of scope)"

# ── Setup local signed repo for sync tests ──
echo "Test 7: Create local signed repo with packages alpha and beta"
# Already initialized in Test 1, reuse it
PUBKEY="$repo_pub"
REPO_KEY="$T/repo/keys/repo.key"
[ -n "$PUBKEY" ] || fail "no pubkey in repo.conf"
[ -n "$REPO_KEY" ] || fail "no key in repo.conf"

mkpkg() {
    rm -rf "$T/pkg"
    mkdir -p "$T/pkg/files/bin"
    printf '{"name": "%s", "version": "%s", "description": "%s", "license": "MIT", "install_bins": ["bin/%s"]}\n' \
        "$1" "$2" "$3" "$1" > "$T/pkg/manifest.json"
    printf '#!/bin/sh\necho "%s %s"\n' "$1" "$2" > "$T/pkg/files/bin/$1"
    chmod +x "$T/pkg/files/bin/$1"
    ( cd "$T" && "$W" pack "$T/pkg" >/dev/null )
    TAG="$("$W" archive-tag)"
    [ -f "$T/$1-$2-$TAG.warp" ] || fail "pack failed for $1 $2"
    "$W" publish "$T/$1-$2-$TAG.warp" --repo "$T/repo" --key "$REPO_KEY" >/dev/null || fail "publish failed for $1 $2"
    # Create symlink at repo root so archive is served by python http.server
    ln -sf "packages/$1-$2-$TAG.warp" "$T/repo/$1-$2-$TAG.warp"
}
mkpkg alpha 1.0.0 "Alpha"
mkpkg beta 1.0.0 "Beta"

RP="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')"
python3 -m http.server "$RP" --bind 127.0.0.1 --directory "$T/repo" >"$T/http.log" 2>&1 &
HTTP=$!
n=0
until curl -s -o /dev/null "http://127.0.0.1:$RP/" 2>/dev/null; do
    n=$((n+1)); [ "$n" -gt 100 ] && fail "http server did not start"
    sleep 0.2
done
ok "repo: alpha 1.0.0 and beta 1.0.0 published and served"

echo "Test 8: Scoped sync - warp node sync with cert scoped to alpha only"
"$W" node sync \
    --repo-url "http://127.0.0.1:$RP" \
    --repo-pubkey "$PUBKEY" \
    --cert cert.json \
    --dir "$T/cache" >/dev/null
# Check alpha was downloaded
ls "$T/cache"/*.warp >/dev/null 2>&1 || fail "no .warp files in cache"
# Should have exactly 1 file (alpha), not beta
cache_count=$(ls "$T/cache"/*.warp 2>/dev/null | wc -l)
[ "$cache_count" -eq 1 ] || fail "expected 1 cached package (alpha), got $cache_count"
ok "sync: alpha downloaded, beta (out of scope) skipped"

echo "Test 9: Re-run sync - idempotent (0 downloaded, 1 cached)"
"$W" node sync \
    --repo-url "http://127.0.0.1:$RP" \
    --repo-pubkey "$PUBKEY" \
    --cert cert.json \
    --dir "$T/cache" >"$T/sync2.out" 2>&1
grep -q "synced: 0 downloaded, 1 cached" "$T/sync2.out" || \
    fail "expected 'synced: 0 downloaded, 1 cached', got: $(cat "$T/sync2.out")"
ok "re-sync is idempotent: 0 downloaded, 1 cached"

echo "Test 10: Negative sync - revoked cert MUST be refused"
# Create revoked.json revoking the cert serial
SERIAL="$(echo "$join_json" | grep -o '"serial":[0-9]*' | cut -d: -f2)"
# Need actual serial from cert
CERT_JSON="$(cat cert.json)"
ACTUAL_SERIAL="$(echo "$CERT_JSON" | grep -o '"serial":[0-9]*' | cut -d: -f2)"
"$W" node revoke --serial "$ACTUAL_SERIAL" --revoked revoked.json --repo-key repo.priv --reason "test revoke" >/dev/null
# Try sync with revoked cert
"$W" node sync \
    --repo-url "http://127.0.0.1:$RP" \
    --repo-pubkey "$PUBKEY" \
    --cert cert.json \
    --dir "$T/cache2" \
    --revoked revoked.json >/dev/null 2>&1 && \
    fail "sync with revoked cert should have been refused"
ok "sync with revoked cert correctly refused"

echo "Test 11: Negative sync - expired cert MUST be refused"
"$W" node sign-cert \
    --repo-key repo.priv \
    --node-pubkey "$node_pub" \
    --node-id node-expired \
    --out cert-expired.json \
    --repo k1os \
    --expires-unix 1000000 >/dev/null
"$W" node sync \
    --repo-url "http://127.0.0.1:$RP" \
    --repo-pubkey "$PUBKEY" \
    --cert cert-expired.json \
    --dir "$T/cache3" >/dev/null 2>&1 && \
    fail "sync with expired cert should have been refused"
ok "sync with expired cert correctly refused"

echo "Test 12: Auto-renewal - 90-day cert with threshold 10 days -> UP-TO-DATE"
"$W" node sign-cert \
    --repo-key repo.priv \
    --node-pubkey "$node_pub" \
    --node-id node-renew-test \
    --out cert-90d.json \
    --repo k1os \
    --days 90 \
    --serial 1000 >/dev/null
"$W" node renew \
    --cert cert-90d.json \
    --repo-key repo.priv \
    --threshold-days 10 >"$T/renew1.out" 2>&1
grep -q "UP-TO-DATE" "$T/renew1.out" || fail "expected UP-TO-DATE, got: $(cat "$T/renew1.out")"
grep -q "serial=1000" "$T/renew1.out" || fail "serial should be unchanged"
ok "renew: 90-day cert with 10-day threshold -> UP-TO-DATE, serial unchanged"

echo "Test 13: Auto-renewal - short-lived cert (5 days) with threshold 30 -> RENEWED"
"$W" node sign-cert \
    --repo-key repo.priv \
    --node-pubkey "$node_pub" \
    --node-id node-short \
    --out cert-short.json \
    --repo k1os \
    --days 5 \
    --serial 2000 >/dev/null
"$W" node renew \
    --cert cert-short.json \
    --repo-key repo.priv \
    --threshold-days 30 \
    --days 90 \
    --out cert-short-renewed.json >"$T/renew2.out" 2>&1
grep -q "RENEWED" "$T/renew2.out" || fail "expected RENEWED, got: $(cat "$T/renew2.out")"
grep -q "serial=2001" "$T/renew2.out" || fail "serial should be incremented to 2001"
ok "renew: 5-day cert with 30-day threshold -> RENEWED, serial incremented"

echo "Test 14: Renewed cert verifies with warp node verify-cert"
"$W" node verify-cert cert-short-renewed.json --repo-pubkey "$repo_pub" >/dev/null
ok "renewed certificate verifies correctly"

echo ""
echo "PASS: all node-sync tests passed"