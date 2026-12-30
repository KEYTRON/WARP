#!/bin/sh
# A node that lies must not win: the client walks every peer, verifies the
# bytes against the signed index and moves on until one of them is honest.
#   1. peer 1 serves the wrong bytes, peer 2 the real archive, the repository
#      does not serve the archive at all -> the install succeeds from peer 2;
#   2. every peer fails (dead port + lying node) -> the repository serves it;
#   3. `warp seed` answers /health and serves the certificate given with --cert.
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

# python3 is here anyway (the http servers below); `ss` and `head -c` are not on every CI box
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
BAD_PEER="$(free_port)"
GOOD_PEER="$(free_port)"
SEED_PORT="$(free_port)"
PLAIN_SEED_PORT="$(free_port)"

# ── private build: the tracker points at a closed port, so a node announces
# into nothing instead of the real one ──
mkdir -p "$T/build" "$T/repo" "$T/pk/files/bin"
cp -r "$ROOT/src" "$ROOT/Makefile" "$T/build/"
rm -f "$T"/build/src/*.o "$T/build/warp"          # stale objects keep the default paths compiled in
( cd "$T/build" && make -s CFLAGS="-O2 -std=c11 -D_GNU_SOURCE -w -DWARP_TRACKER_URL='\"http://127.0.0.1:9/warp\"'" >/dev/null )
W="$T/build/warp"
[ -x "$W" ] || fail "build"
TAG="$("$W" archive-tag)"

# ── a signed repository with demo@1.0.0 ──
printf '{"name": "demo", "version": "1.0.0", "description": "failover demo", "install_bins": ["bin/demo"]}\n' > "$T/pk/manifest.json"
printf '#!/bin/sh\necho demo 1.0.0\n' > "$T/pk/files/bin/demo"
chmod +x "$T/pk/files/bin/demo"
( cd "$T" && "$W" pack "$T/pk" >/dev/null )
ARCHIVE="$T/demo-1.0.0-$TAG.warp"
[ -f "$ARCHIVE" ] || fail "warp pack produced no archive"
"$W" repo init "$T/repo" --name labrepo --url "http://127.0.0.1:$REPO_PORT" >/dev/null || fail "repo init"
"$W" publish "$ARCHIVE" --repo "$T/repo" --notes "1.0.0" >/dev/null || fail "publish"
PUBKEY="$(grep '^pubkey=' "$T/repo/repo.conf" | cut -d= -f2)"
[ -n "$PUBKEY" ] || fail "no pubkey in repo.conf"
SERVED_ARCHIVE="$T/repo/packages/demo-1.0.0-$TAG.warp"
[ -f "$SERVED_ARCHIVE" ] || fail "the published archive is not in packages/"
SHA="$("$W" sha256 "$SERVED_ARCHIVE" | cut -d' ' -f1)"
[ -n "$SHA" ] || fail "cannot hash the archive"
start_http "$REPO_PORT" "$T/repo" "$T/repo.log"

# ── two mock nodes speaking the seed protocol: /warp/v1/pkg/<sha256> ──
mkdir -p "$T/peer-bad/warp/v1/pkg" "$T/peer-good/warp/v1/pkg"
printf 'this is not the archive the index describes\n' > "$T/peer-bad/warp/v1/pkg/$SHA"
cp "$SERVED_ARCHIVE" "$T/peer-good/warp/v1/pkg/$SHA"
[ "$("$W" sha256 "$T/peer-bad/warp/v1/pkg/$SHA" | cut -d' ' -f1)" != "$SHA" ] \
    || fail "the corrupted peer serves the right bytes — the test would prove nothing"
start_http "$BAD_PEER"  "$T/peer-bad"  "$T/peer-bad.log"
start_http "$GOOD_PEER" "$T/peer-good" "$T/peer-good.log"

# ── 1. corrupted peer -> failover to the healthy one ─────────────
"$W" --root "$T/r1" repo add labrepo "http://127.0.0.1:$REPO_PORT" --pubkey "$PUBKEY" >/dev/null || fail "repo add"
"$W" --root "$T/r1" repo disable k1os >/dev/null 2>&1 || true
"$W" --root "$T/r1" update >/dev/null || fail "warp update (r1)"
mv "$SERVED_ARCHIVE" "$T/archive.away"      # the repository keeps its index, loses the bytes
curl -sf -o /dev/null "http://127.0.0.1:$REPO_PORT/packages/demo-1.0.0-$TAG.warp" \
    && fail "the repository still serves the archive — only the peers can answer"

if ! WARP_PEERS="http://127.0.0.1:$BAD_PEER,http://127.0.0.1:$GOOD_PEER" \
        "$W" --root "$T/r1" install demo >"$T/r1.log" 2>&1; then
    cat "$T/r1.log"
    fail "install with a lying first peer"
fi
grep -q "served bad sha256" "$T/r1.log" || { cat "$T/r1.log"; fail "peer 1 was not rejected for its sha256"; }
grep -q "Peer 2/" "$T/r1.log"           || { cat "$T/r1.log"; fail "the client never reached peer 2"; }
grep -q "downloaded from peer 2" "$T/r1.log" || { cat "$T/r1.log"; fail "the archive did not come from peer 2"; }
"$W" --root "$T/r1" list 2>/dev/null | grep -q demo || fail "demo is not installed in r1"
ok "peer 1 served bad sha256, the client failed over to peer 2 and installed demo"

# ── 2. every peer fails -> the repository serves the archive ─────
mv "$T/archive.away" "$SERVED_ARCHIVE"
curl -sf -o /dev/null "http://127.0.0.1:$REPO_PORT/packages/demo-1.0.0-$TAG.warp" \
    || fail "the repository does not serve the archive again"
"$W" --root "$T/r2" repo add labrepo "http://127.0.0.1:$REPO_PORT" --pubkey "$PUBKEY" >/dev/null || fail "repo add (r2)"
"$W" --root "$T/r2" repo disable k1os >/dev/null 2>&1 || true
"$W" --root "$T/r2" update >/dev/null || fail "warp update (r2)"

if ! WARP_PEERS="http://127.0.0.1:1,http://127.0.0.1:$BAD_PEER" \
        "$W" --root "$T/r2" install demo >"$T/r2.log" 2>&1; then
    cat "$T/r2.log"
    fail "install with only dead or lying peers"
fi
grep -q "served bad sha256" "$T/r2.log" || { cat "$T/r2.log"; fail "the lying peer was not tried"; }
grep -q "P2P failed" "$T/r2.log"        || { cat "$T/r2.log"; fail "no fallback to the repository happened"; }
grep -q "SHA256 verified" "$T/r2.log"   || { cat "$T/r2.log"; fail "the repository download was not verified"; }
"$W" --root "$T/r2" list 2>/dev/null | grep -q demo || fail "demo is not installed in r2"
ok "dead port and lying peer both failed, the repository served and verified demo"

# ── 3. the node answers /health, and /cert when it has one ───────
printf '{"node": "demo", "pubkey": "00ff", "issued": 1}\n' > "$T/fake-cert.json"
"$W" --root "$T/r2" seed --port "$SEED_PORT" --cert "$T/fake-cert.json" >"$T/seed.log" 2>&1 </dev/null &
SEED_PID=$!
PIDS="$PIDS $SEED_PID"
wait_http "$SEED_PORT" /health || { cat "$T/seed.log"; fail "warp seed never answered /health"; }

health="$(curl -sf "http://127.0.0.1:$SEED_PORT/health")" || fail "GET /health"
echo "$health" | grep -q '"status":"ok"'  || fail "/health is not ok: $health"
echo "$health" | grep -q '"cert":true'    || fail "/health does not know about the certificate: $health"
echo "$health" | grep -q '"version":"'    || fail "/health carries no version: $health"
echo "$health" | grep -q '"served":'      || fail "/health carries no served counter: $health"
echo "$health" | grep -q '"packages":[1-9]' || fail "/health reports no packages although demo is installed: $health"

cert="$(curl -sf "http://127.0.0.1:$SEED_PORT/cert")" || fail "GET /cert"
echo "$cert" | grep -q '"node": "demo"' || fail "/cert did not serve the certificate: $cert"

kill "$SEED_PID" 2>/dev/null || true
wait "$SEED_PID" 2>/dev/null || true
ok "/health reports ok and one package, /cert serves the certificate of --cert"

# a node started without --cert has no certificate to give
"$W" --root "$T/r2" seed --port "$PLAIN_SEED_PORT" >"$T/seed-plain.log" 2>&1 </dev/null &
SEED_PID=$!
PIDS="$PIDS $SEED_PID"
wait_http "$PLAIN_SEED_PORT" /health || { cat "$T/seed-plain.log"; fail "the plain node never answered /health"; }
code="$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PLAIN_SEED_PORT/cert")"
[ "$code" = "404" ] || fail "a node without a certificate answered /cert with $code, not 404"
kill "$SEED_PID" 2>/dev/null || true
wait "$SEED_PID" 2>/dev/null || true
ok "a node without --cert answers /cert with 404"

echo "PASS: node-failover"
