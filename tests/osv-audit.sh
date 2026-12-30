#!/bin/sh
# osv-audit.sh: portable POSIX sh test suite for tools/check-osv.py
# Runs 100% offline with --offline-fixture; requires only python3 + sh.

# Do not use 'set -e' - we handle errors manually in test functions

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
TOOLS_DIR="$SCRIPT_DIR/../tools"
RECIPES_DIR="$SCRIPT_DIR/../recipes/k1os"

# Test counter
TESTS_RUN=0
TESTS_PASS=0
TESTS_FAIL=0

# Colors (disabled if not a tty)
if [ -t 1 ]; then
    RED='\033[0;31m'
    GREEN='\033[0;32m'
    YELLOW='\033[1;33m'
    NC='\033[0m'
else
    RED=''
    GREEN=''
    YELLOW=''
    NC=''
fi

pass() {
    TESTS_RUN=$((TESTS_RUN + 1))
    TESTS_PASS=$((TESTS_PASS + 1))
    printf "${GREEN}PASS${NC}: %s\n" "$1"
}

fail() {
    TESTS_RUN=$((TESTS_RUN + 1))
    TESTS_FAIL=$((TESTS_FAIL + 1))
    printf "${RED}FAIL${NC}: %s\n" "$1"
}

run_test() {
    local name="$1"
    shift
    local expected_code="$1"
    shift
    local cmd="$*"

    output=$(eval "$cmd" 2>&1)
    actual_code=$?

    if [ "$actual_code" -eq "$expected_code" ]; then
        pass "$name (exit $actual_code)"
    else
        fail "$name (expected exit $expected_code, got $actual_code)"
        echo "  Command: $cmd"
        echo "  Output:"
        echo "$output" | sed 's/^/    /'
    fi
}

run_test_contains() {
    local name="$1"
    shift
    local expected_code="$1"
    shift
    local expected_text="$1"
    shift
    local cmd="$*"

    output=$(eval "$cmd" 2>&1)
    actual_code=$?

    if [ "$actual_code" -ne "$expected_code" ]; then
        fail "$name (expected exit $expected_code, got $actual_code)"
        echo "  Command: $cmd"
        echo "  Output:"
        echo "$output" | sed 's/^/    /'
        return
    fi

    if echo "$output" | grep -q "$expected_text"; then
        pass "$name (exit $actual_code, contains '$expected_text')"
    else
        fail "$name (exit $actual_code, missing '$expected_text')"
        echo "  Command: $cmd"
        echo "  Output:"
        echo "$output" | sed 's/^/    /'
    fi
}

# Create temporary directory for fixtures
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT INT TERM

# Create clean fixture (no vulnerabilities)
cat > "$T/clean.json" <<'EOF'
{
  "results": [
    {"vulns": []},
    {"vulns": []},
    {"vulns": []},
    {"vulns": []},
    {"vulns": []},
    {"vulns": []},
    {"vulns": []},
    {"vulns": []}
  ]
}
EOF

# Create vulnerable fixture with mock CVE
cat > "$T/vuln.json" <<'EOF'
{
  "results": [
    {
      "vulns": [
        {
          "id": "CVE-2026-99999",
          "modified": "2026-12-30T00:00:00Z"
        }
      ]
    },
    {"vulns": []},
    {"vulns": []},
    {"vulns": []},
    {"vulns": []},
    {"vulns": []},
    {"vulns": []},
    {"vulns": []}
  ]
}
EOF

# Create index.json fixture
cat > "$T/index.json" <<'EOF'
{
  "packages": {
    "rust": {"version": "1.79.0", "osv": {"ecosystem": "crates.io"}},
    "go": {"version": "1.23.0", "osv": {"ecosystem": "Go"}},
    "node": {"version": "22.11.0", "osv": {"ecosystem": "npm"}},
    "jq": {"version": "1.7.1", "osv": {"ecosystem": ""}},
    "ripgrep": {"version": "14.1.0", "osv": {"ecosystem": "crates.io"}},
    "btop": {"version": "1.4.0", "osv": {"ecosystem": ""}},
    "tailscale": {"version": "1.74.0", "osv": {"ecosystem": ""}},
    "warp": {"version": "0.4.18", "osv": {"ecosystem": ""}}
  }
}
EOF

# Create fixture for ad-hoc package check
cat > "$T/adhoc_vuln.json" <<'EOF'
{
  "results": [
    {
      "vulns": [
        {
          "id": "GHSA-xxxx-xxxx-xxxx",
          "modified": "2026-12-30T00:00:00Z"
        }
      ]
    }
  ]
}
EOF

cat > "$T/adhoc_clean.json" <<'EOF'
{
  "results": [
    {"vulns": []}
  ]
}
EOF

# Create malformed fixture
echo 'not valid json' > "$T/malformed.json"

# Test 1: Clean recipes with clean fixture -> exit 0, prints OK
run_test_contains "clean recipes" 0 "OK" \
    "python3 $TOOLS_DIR/check-osv.py --recipes $RECIPES_DIR --offline-fixture $T/clean.json"

# Test 2: Index with vulnerable fixture -> exit 2, contains URGENT and CVE-2026-99999
run_test_contains "vulnerable index" 2 "URGENT" \
    "python3 $TOOLS_DIR/check-osv.py --index $T/index.json --offline-fixture $T/vuln.json"
run_test_contains "vulnerable index has CVE" 2 "CVE-2026-99999" \
    "python3 $TOOLS_DIR/check-osv.py --index $T/index.json --offline-fixture $T/vuln.json"

# Test 3: JSON mode returns valid JSON with urgent=1 and findings containing CVE
json_out=$(python3 "$TOOLS_DIR/check-osv.py" --index "$T/index.json" --offline-fixture "$T/vuln.json" --json 2>&1 || true)
if echo "$json_out" | python3 -m json.tool >/dev/null 2>&1; then
    urgent=$(echo "$json_out" | python3 -c "import sys, json; print(json.load(sys.stdin).get('urgent', -1))")
    if [ "$urgent" = "1" ]; then
        pass "json mode valid, urgent=1"
    else
        fail "json mode urgent=$urgent (expected 1)"
        echo "  Output: $json_out"
    fi
    findings=$(echo "$json_out" | python3 -c "import sys, json; print(json.dumps(json.load(sys.stdin).get('findings', [])))")
    if echo "$findings" | grep -q "CVE-2026-99999"; then
        pass "json findings contain CVE-2026-99999"
    else
        fail "json findings missing CVE-2026-99999"
        echo "  Findings: $findings"
    fi
else
    fail "json mode output not valid JSON"
    echo "  Output: $json_out"
fi

# Test 4: --pr-label outputs urgent-security when vulnerable, nothing when clean
pr_label_vuln=$(python3 "$TOOLS_DIR/check-osv.py" --index "$T/index.json" --offline-fixture "$T/vuln.json" --pr-label 2>&1 || true)
if echo "$pr_label_vuln" | grep -q "urgent-security"; then
    pass "pr-label vulnerable outputs urgent-security"
else
    fail "pr-label vulnerable missing urgent-security"
    echo "  Output: $pr_label_vuln"
fi

pr_label_clean=$(python3 "$TOOLS_DIR/check-osv.py" --recipes "$RECIPES_DIR" --offline-fixture "$T/clean.json" --pr-label 2>&1 || true)
if [ -z "$(echo "$pr_label_clean" | tr -d ' \n\r\t')" ]; then
    pass "pr-label clean outputs nothing"
else
    fail "pr-label clean should output nothing, got: $pr_label_clean"
fi

# Test 5: --package ad-hoc check with fixture
run_test_contains "ad-hoc package check" 2 "URGENT" \
    "python3 $TOOLS_DIR/check-osv.py --package demo@1.2.3:crates.io --offline-fixture $T/adhoc_vuln.json"
run_test_contains "ad-hoc package check has GHSA" 2 "GHSA-xxxx-xxxx-xxxx" \
    "python3 $TOOLS_DIR/check-osv.py --package demo@1.2.3:crates.io --offline-fixture $T/adhoc_vuln.json"

run_test_contains "ad-hoc clean package" 0 "OK" \
    "python3 $TOOLS_DIR/check-osv.py --package demo@1.2.3:crates.io --offline-fixture $T/adhoc_clean.json"

# Test 6: Missing/malformed fixture -> exit 1
run_test "missing fixture" 1 \
    "python3 $TOOLS_DIR/check-osv.py --recipes $RECIPES_DIR --offline-fixture $T/nonexistent.json"

run_test "malformed fixture" 1 \
    "python3 $TOOLS_DIR/check-osv.py --recipes $RECIPES_DIR --offline-fixture $T/malformed.json"

# Summary
echo ""
echo "=== SUMMARY ==="
echo "Tests run:  $TESTS_RUN"
echo "Passed:     $TESTS_PASS"
echo "Failed:     $TESTS_FAIL"

if [ "$TESTS_FAIL" -gt 0 ]; then
    exit 1
fi
exit 0