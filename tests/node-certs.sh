#!/bin/sh
# warp node certificates test suite
# 100% POSIX sh + Linux + Alpine musl + macOS + Termux compatible
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$HERE/.."
W="${WARP:-$ROOT/warp}"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok: $*"; }

cd "$T"

# ── 1. Generate repo keypair (warp keygen) and node keypair (warp node keygen), check 0600 permissions ──
echo "Test 1: Generate keypairs and check permissions"
"$W" keygen repo.priv repo.pub >/dev/null
"$W" node keygen node >/dev/null

# Check private key permissions are 0600
# Portable stat: Linux uses -c, BSD/macOS uses -f
perm_repo="$(stat -c %a repo.priv 2>/dev/null || stat -f %Lp repo.priv 2>/dev/null)"
perm_node="$(stat -c %a node.priv 2>/dev/null || stat -f %Lp node.priv 2>/dev/null)"
[ "$perm_repo" = "600" ] || fail "repo.priv must be 0600 (got $perm_repo)"
[ "$perm_node" = "600" ] || fail "node.priv must be 0600 (got $perm_node)"

# Verify public keys match
repo_pub="$("$W" pubkey repo.priv)"
node_pub="$("$W" pubkey node.priv)"
[ "$repo_pub" = "$(cat repo.pub)" ] || fail "repo pubkey mismatch"
[ "$node_pub" = "$(cat node.pub)" ] || fail "node pubkey mismatch"
ok "keypairs generated, permissions 0600, pubkeys derivable"

# ── 2. Sign a valid node cert with --scope warp,k1os/* --days 30 --serial 42 ──
echo "Test 2: Sign valid node cert and verify"
"$W" node sign-cert \
    --repo-key repo.priv \
    --node-pubkey "$node_pub" \
    --node-id node-eu-1 \
    --out cert.json \
    --repo k1os \
    --days 30 \
    --serial 42 \
    --scope "warp,k1os/*" >/dev/null

# Verify with --package warp (should succeed)
"$W" node verify-cert cert.json --repo-pubkey "$repo_pub" --package warp >/dev/null
ok "verify-cert --package warp OK"

# Verify with --package k1os/base (should succeed - namespace prefix match)
"$W" node verify-cert cert.json --repo-pubkey "$repo_pub" --package "k1os/base" >/dev/null
ok "verify-cert --package k1os/base OK (namespace delegation)"

# ── 3. Namespace delegation negative test: verify-cert --package otherpkg MUST be refused ──
echo "Test 3: Namespace delegation negative test"
"$W" node verify-cert cert.json --repo-pubkey "$repo_pub" --package otherpkg >/dev/null 2>&1 && \
    fail "verify-cert with otherpkg should have been refused"
ok "verify-cert --package otherpkg correctly refused"

# ── 4. Tampered cert test: modify a byte in cert.json -> verify-cert MUST be refused ──
echo "Test 4: Tampered cert test"
cp cert.json cert-tampered.json
# Flip a byte in the JSON (change "node-eu-1" to "node-eu-2")
# Using sed to avoid perl/python dependency
sed -i 's/node-eu-1/node-eu-2/' cert-tampered.json 2>/dev/null || \
    sed -i '' 's/node-eu-1/node-eu-2/' cert-tampered.json 2>/dev/null || \
    fail "sed failed"
"$W" node verify-cert cert-tampered.json --repo-pubkey "$repo_pub" >/dev/null 2>&1 && \
    fail "tampered cert should have been refused"
ok "tampered cert correctly refused"

# ── 5. Wrong repo pubkey test -> verify-cert MUST be refused ──
echo "Test 5: Wrong repo pubkey test"
"$W" keygen wrong.priv wrong.pub >/dev/null
wrong_pub="$(cat wrong.pub)"
"$W" node verify-cert cert.json --repo-pubkey "$wrong_pub" >/dev/null 2>&1 && \
    fail "wrong repo pubkey should have been refused"
ok "wrong repo pubkey correctly refused"

# ── 6. Expired cert test: sign with --expires-unix 1000000 -> verify-cert MUST be refused ──
echo "Test 6: Expired cert test"
"$W" node sign-cert \
    --repo-key repo.priv \
    --node-pubkey "$node_pub" \
    --node-id node-expired \
    --out cert-expired.json \
    --repo k1os \
    --expires-unix 1000000 >/dev/null

"$W" node verify-cert cert-expired.json --repo-pubkey "$repo_pub" >/dev/null 2>&1 && \
    fail "expired cert should have been refused"
ok "expired cert correctly refused"

# ── 7. Revocation test: warp node revoke --serial 42 --revoked revoked.json --repo-key repo.priv ──
echo "Test 7: Revocation test"
"$W" node revoke --serial 42 --revoked revoked.json --repo-key repo.priv --reason "compromised" >/dev/null

# Verify that cert with serial 42 is now refused
"$W" node verify-cert cert.json --repo-pubkey "$repo_pub" --revoked revoked.json >/dev/null 2>&1 && \
    fail "revoked cert (serial 42) should have been refused"
ok "revoked cert (serial 42) correctly refused"

# ── 8. Tampered revoked.json test -> verify-cert --revoked revoked.json MUST be refused ──
echo "Test 8: Tampered revoked.json test"
cp revoked.json revoked-tampered.json
sed -i 's/compromised/tampered/' revoked-tampered.json 2>/dev/null || \
    sed -i '' 's/compromised/tampered/' revoked-tampered.json 2>/dev/null || \
    fail "sed failed on revoked.json"

# Use a non-revoked cert (we'll create one) but with tampered revoked.json
"$W" node sign-cert \
    --repo-key repo.priv \
    --node-pubkey "$node_pub" \
    --node-id node-test \
    --out cert-test.json \
    --repo k1os \
    --days 30 \
    --serial 999 >/dev/null

"$W" node verify-cert cert-test.json --repo-pubkey "$repo_pub" --revoked revoked-tampered.json >/dev/null 2>&1 && \
    fail "tampered revoked.json should have been refused"
ok "tampered revoked.json correctly refused"

# ── 9. Non-revoked cert (serial 43) STILL verifies against the same valid revoked.json ──
echo "Test 9: Non-revoked cert still verifies"
"$W" node sign-cert \
    --repo-key repo.priv \
    --node-pubkey "$node_pub" \
    --node-id node-ok \
    --out cert-ok.json \
    --repo k1os \
    --days 30 \
    --serial 43 >/dev/null

"$W" node verify-cert cert-ok.json --repo-pubkey "$repo_pub" --revoked revoked.json >/dev/null
ok "non-revoked cert (serial 43) verifies against valid revoked.json"

# Also verify the original cert (serial 42) fails with valid revoked.json (already tested in test 7)
# And test that revoked.json signature is valid
"$W" node verify-cert cert-ok.json --repo-pubkey "$repo_pub" --revoked revoked.json --package warp >/dev/null
ok "non-revoked cert with package scope works with revoked.json"

echo ""
echo "PASS: all node-certs tests passed"