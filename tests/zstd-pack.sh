#!/bin/sh
# SPDX-License-Identifier: MIT
# Test warp pack --zstd and auto-detection

set -e

# Skip cleanly if zstd is not available
command -v zstd >/dev/null 2>&1 || {
    echo "SKIP: zstd not in PATH, skipping zstd-pack tests"
    exit 0
}

# Use absolute path to warp binary
WARP="$(cd "$(dirname "$0")/.." && pwd)/warp"
TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT INT TERM

echo "=== Test 1: Pack with --zstd, verify magic bytes ==="
mkdir -p "$TMPDIR/pkg1/files"
cat > "$TMPDIR/pkg1/manifest.json" <<'EOF'
{"name":"zstdtest","version":"1.0.0","description":"Test zstd"}
EOF
echo "hello" > "$TMPDIR/pkg1/files/test.txt"
cd "$TMPDIR"
"$WARP" pack --zstd pkg1 -o zstdpkg.warp 2>&1 | grep -q "Created: zstdpkg.warp"
# Check magic bytes: zstd = 28 b5 2f fd
MAGIC=$(od -x zstdpkg.warp | head -1 | awk '{print $2 $3}')
if [ "$MAGIC" != "b528fd2f" ]; then
    echo "FAIL: Expected zstd magic b528fd2f, got $MAGIC"
    exit 1
fi
echo "  PASS: zstd magic bytes verified (28 b5 2f fd)"

echo "=== Test 2: Pack without --zstd (default gzip), verify magic bytes ==="
mkdir -p "$TMPDIR/pkg2/files"
cat > "$TMPDIR/pkg2/manifest.json" <<'EOF'
{"name":"gztest","version":"1.0.0","description":"Test gzip"}
EOF
echo "hello" > "$TMPDIR/pkg2/files/test.txt"
"$WARP" pack pkg2 -o gzpkg.warp 2>&1 | grep -q "Created: gzpkg.warp"
# Check magic bytes: gzip = 1f 8b
MAGIC=$(od -x gzpkg.warp | head -1 | awk '{print $2}')
if [ "$MAGIC" != "8b1f" ]; then
    echo "FAIL: Expected gzip magic 1f8b, got $MAGIC"
    exit 1
fi
echo "  PASS: gzip magic bytes verified (1f 8b)"

echo "=== Test 3: Publish both to local repo, verify manifest extraction ==="
REPO="$TMPDIR/repo"
# Start HTTP server for the repo FIRST so we can use --url-base
REPO_PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')
python3 -m http.server "$REPO_PORT" --bind 127.0.0.1 --directory "$REPO" >"$TMPDIR/http.log" 2>&1 &
HTTP_PID=$!
trap 'kill "$HTTP_PID" 2>/dev/null; rm -rf "$TMPDIR"' EXIT INT TERM
sleep 1

"$WARP" repo init "$REPO" --name testrepo --url "http://127.0.0.1:$REPO_PORT" 2>&1 | grep -q "Repository initialized"
"$WARP" publish zstdpkg.warp --repo "$REPO" 2>&1 | grep -q "Published"
"$WARP" publish gzpkg.warp --repo "$REPO" 2>&1 | grep -q "Published"
echo "  PASS: Both packages published"

echo "=== Test 4: Install both packages, verify extracted files ==="

# Need to add the repo first
PUBKEY=$(grep '^pubkey=' "$REPO/repo.conf" | cut -d= -f2)
"$WARP" --root "$TMPDIR/root1" repo add testrepo "http://127.0.0.1:$REPO_PORT" --pubkey "$PUBKEY" 2>&1 | grep -q "Added repository"
"$WARP" --root "$TMPDIR/root1" update 2>&1 | grep -q "Index updated"

# zstd package
"$WARP" --root "$TMPDIR/root1" --platform linux-x86_64 install zstdtest 2>&1 | grep -q "Installed: zstdtest"
# Find the extracted file (path varies by OS: /var/lib/warp or /opt/warp)
if ! find "$TMPDIR/root1" -name "test.txt" -path "*/zstdtest-*/files/*" 2>/dev/null | grep -q .; then
    echo "FAIL: zstd package files not extracted"
    kill "$HTTP_PID" 2>/dev/null
    exit 1
fi
echo "  PASS: zstd package installed and files extracted"

# gzip package
"$WARP" --root "$TMPDIR/root2" repo add testrepo "http://127.0.0.1:$REPO_PORT" --pubkey "$PUBKEY" 2>&1 | grep -q "Added repository"
"$WARP" --root "$TMPDIR/root2" update 2>&1 | grep -q "Index updated"
"$WARP" --root "$TMPDIR/root2" --platform linux-x86_64 install gztest 2>&1 | grep -q "Installed: gztest"
if ! find "$TMPDIR/root2" -name "test.txt" -path "*/gztest-*/files/*" 2>/dev/null | grep -q .; then
    echo "FAIL: gzip package files not extracted"
    kill "$HTTP_PID" 2>/dev/null
    exit 1
fi
echo "  PASS: gzip package installed and files extracted"

kill "$HTTP_PID" 2>/dev/null

echo "=== Test 5: warp list and warp info on zstd package ==="
"$WARP" --root "$TMPDIR/root1" --platform linux-x86_64 list 2>&1 | grep -q "zstdtest"
"$WARP" --root "$TMPDIR/root1" --platform linux-x86_64 info zstdtest 2>&1 | grep -q "zstdtest"
echo "  PASS: warp list and warp info work on zstd package"

echo ""
echo "ALL TESTS PASSED!"