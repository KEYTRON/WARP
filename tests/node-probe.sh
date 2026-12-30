#!/bin/sh
# `warp probe` answers the first question a node owner asks: which of my peers
# are up, how fast are they, what do they hold, and can they show a certificate?
#   1. two live nodes and one dead port -> both up, the dead one down, and the
#      node seeded with --cert reports the certificate it was given;
#   2. --json (through WARP_PEERS) is valid JSON with the same counts;
#   3. every peer down -> non-zero exit; no peers at all -> non-zero exit.
# Portable POSIX sh, isolated roots under mktemp, loopback servers only.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$HERE/.."
T="$(mktemp -d)"
PIDS=""
cleanup() {
    for p in $PIDS; do kill "$p" 2>/dev/null || true; done
    rm -rf "$T"
}
trap cleanup EXIT INT TERM
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "ok: $*"; }

free_port() {
    python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()'
}
start_http() {   # start_http <port> <dir> <log>
    python3 -m http.server "$1" --bind 127.0.0.1 --directory "$2" >"$3" 2>&1 &
    PIDS="$PIDS $!"
    i=0
    while ! curl -sf -o /dev/null "http://127.0.0.1:$1/"; do
        i=$((i+1)); [ "$i" -gt 100 ] && fail "http server on port $1 did not start"
        sleep 0.2
    done
}
wait_http() {    # wait_http <port> <path>
    i=0
    while ! curl -sf -o /dev/null "http://127.0.0.1:$1$2"; do
        i=$((i+1)); [ "$i" -gt 100 ] && return 1
        sleep 0.2
    done
}

REPO_PORT="$(free_port)"
P1="$(free_port)"
P2="$(free_port)"

# ── private build: the tracker points at a closed port, so a node announces
# into nothing instead of the real one ──
mkdir -p "$T/build" "$T/repo" "$T/pk/files/bin"
cp -r "$ROOT/src" "$ROOT/Makefile" "$T/build/"
rm -f "$T"/build/src/*.o "$T/build/warp"          # stale objects keep the default paths compiled in
( cd "$T/build" && make -s CFLAGS="-O2 -std=c11 -D_GNU_SOURCE -w -DWARP_TRACKER_URL='\"http://127.0.0.1:9/warp\"'" >/dev/null )
W="$T/build/warp"
[ -x "$W" ] || fail "build"
TAG="$("$W" archive-tag)"

# ── a signed repository with demo@1.0.0, installed into both nodes ──
printf '{"name": "demo", "version": "1.0.0", "description": "probe demo", "install_bins": ["bin/demo"]}\n' > "$T/pk/manifest.json"
printf '#!/bin/sh\necho demo 1.0.0\n' > "$T/pk/files/bin/demo"
chmod +x "$T/pk/files/bin/demo"
( cd "$T" && "$W" pack "$T/pk" >/dev/null )
ARCHIVE="$T/demo-1.0.0-$TAG.warp"
[ -f "$ARCHIVE" ] || fail "warp pack produced no archive"
"$W" repo init "$T/repo" --name labrepo --url "http://127.0.0.1:$REPO_PORT" >/dev/null || fail "repo init"
"$W" publish "$ARCHIVE" --repo "$T/repo" --notes "1.0.0" >/dev/null || fail "publish"
PUBKEY="$(grep '^pubkey=' "$T/repo/repo.conf" | cut -d= -f2)"
[ -n "$PUBKEY" ] || fail "no pubkey in repo.conf"
start_http "$REPO_PORT" "$T/repo" "$T/repo.log"

for r in r1 r2; do
    "$W" --root "$T/$r" repo add labrepo "http://127.0.0.1:$REPO_PORT" --pubkey "$PUBKEY" >/dev/null || fail "repo add ($r)"
    "$W" --root "$T/$r" repo disable k1os >/dev/null 2>&1 || true
    "$W" --root "$T/$r" update >/dev/null || fail "warp update ($r)"
    "$W" --root "$T/$r" install demo >"$T/$r.log" 2>&1 || { cat "$T/$r.log"; fail "install demo ($r)"; }
done

# ── one node with a certificate, one without, and a dead port ───
EXPIRES=$(( $(date +%s) + 30 * 86400 ))
printf '{"node_id": "warp-probe-node-1", "serial": 4242, "expires": %s}\n' "$EXPIRES" > "$T/cert.json"

"$W" --root "$T/r1" seed --port "$P1" --cert "$T/cert.json" >"$T/seed1.log" 2>&1 </dev/null &
SEED1=$!
PIDS="$PIDS $SEED1"
wait_http "$P1" /health || { cat "$T/seed1.log"; fail "the certified node never answered /health"; }

"$W" --root "$T/r2" seed --port "$P2" >"$T/seed2.log" 2>&1 </dev/null &
SEED2=$!
PIDS="$PIDS $SEED2"
wait_http "$P2" /health || { cat "$T/seed2.log"; fail "the plain node never answered /health"; }

PEERS="http://127.0.0.1:$P1,http://127.0.0.1:$P2,http://127.0.0.1:1"

# ── 1. the human table: two up, one down, the certificate named ──
if ! "$W" probe --peers "$PEERS" >"$T/probe1.log" 2>&1; then
    cat "$T/probe1.log"; fail "probe exited non-zero although two nodes are up"
fi
cat "$T/probe1.log"
[ "$(grep -c 'UP' "$T/probe1.log" || true)"   = "2" ] || { cat "$T/probe1.log"; fail "not two UP rows"; }
[ "$(grep -c 'DOWN' "$T/probe1.log" || true)" = "1" ] || { cat "$T/probe1.log"; fail "not one DOWN row"; }
grep -q 'yes (warp-probe-node-1)' "$T/probe1.log" \
    || { cat "$T/probe1.log"; fail "the certified node's certificate is not reported"; }
[ "$(grep -c 'yes (' "$T/probe1.log" || true)" = "1" ] \
    || { cat "$T/probe1.log"; fail "a node without --cert must not report a certificate"; }
grep -q ' ms ' "$T/probe1.log" || { cat "$T/probe1.log"; fail "no latency reported"; }
grep -q "http://127.0.0.1:$P1" "$T/probe1.log" || fail "peer 1 is missing from the table"
grep -q "http://127.0.0.1:$P2" "$T/probe1.log" || fail "peer 2 is missing from the table"
ok "probe: two UP, one DOWN, latency measured, /cert of the certified node named"

# ── 2. --json, the peers from WARP_PEERS ─────────────────────────
if ! WARP_PEERS="$PEERS" "$W" probe --json >"$T/probe.json" 2>"$T/probe-json.err"; then
    cat "$T/probe-json.err"; fail "probe --json exited non-zero although two nodes are up"
fi
python3 - "$T/probe.json" <<'PY' || fail "probe --json did not describe the three peers correctly"
import json, sys
d = json.load(open(sys.argv[1]))
assert d["total"] == 3, d
assert d["up"] == 2, d
assert d["down"] == 1, d
assert len(d["nodes"]) == 3, d
up = [n for n in d["nodes"] if n["status"] == "up"]
down = [n for n in d["nodes"] if n["status"] == "down"]
assert len(up) == 2 and len(down) == 1, d
for n in up:
    assert isinstance(n["latency_ms"], int) and n["latency_ms"] >= 0, n
    assert n["version"], n
certified = [n for n in up if n.get("node_id") == "warp-probe-node-1"]
assert len(certified) == 1, d
assert certified[0]["cert"] is True and certified[0]["cert_ok"] is True, certified
assert certified[0]["serial"] == "4242", certified
assert isinstance(certified[0]["expires"], int) and certified[0]["expires"] > 0, certified
plain = [n for n in up if n["url"] != certified[0]["url"]][0]
assert plain["cert"] is False, plain
assert down[0]["version"] is None and down[0]["latency_ms"] is None, down
PY
ok "probe --json: total 3, up 2, down 1, node_id/serial/expires of the certified node"

# ── 3. only dead peers -> non-zero ───────────────────────────────
if "$W" probe --peers "http://127.0.0.1:1" >"$T/probe-down.log" 2>&1; then
    cat "$T/probe-down.log"; fail "probe exited 0 although every peer is down"
fi
grep -q 'DOWN' "$T/probe-down.log" || { cat "$T/probe-down.log"; fail "the dead peer is not shown as DOWN"; }
ok "probe: every peer down exits non-zero"

# ── 4. no peers at all -> non-zero, with a way out ───────────────
if WARP_PEERS= WARP_NO_P2P=1 "$W" probe >"$T/probe-none.log" 2>&1; then
    cat "$T/probe-none.log"; fail "probe exited 0 without a single peer"
fi
grep -q -- '--peers' "$T/probe-none.log" || { cat "$T/probe-none.log"; fail "the no-peer message does not say how to name peers"; }
ok "probe: no peers exits non-zero and points at --peers"

kill "$SEED1" "$SEED2" 2>/dev/null || true
wait "$SEED1" 2>/dev/null || true
wait "$SEED2" 2>/dev/null || true

echo "PASS: node-probe"
