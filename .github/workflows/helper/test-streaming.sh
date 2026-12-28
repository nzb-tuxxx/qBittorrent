#!/usr/bin/env bash
# Run only on an isolated Linux CI runner. Both peers and WebUIs bind to loopback.
set -euo pipefail

binary=$(realpath -s "$1")
work=$(mktemp -d "${RUNNER_TEMP:?}/stream-test.XXXXXXXX")
cd "$work"
pids=()
cleanup() {
    local status=$?
    for pid in "${pids[@]}"; do
        kill "$pid" 2>/dev/null || true
    done
    wait || true
    if (( status != 0 )); then
        cat ./*.log
    fi
}
trap cleanup EXIT

# The second file starts inside the first piece. Corrupt only a middle
# piece on the leecher so that the tail is available before completion.
python3 - <<'PY'
from hashlib import sha1
from pathlib import Path
from random import Random

piece = 262144
prefix = b'prefix' * 123
movie = Random(17).randbytes(12 * piece + 777)
payload = prefix + movie
hashes = b''.join(sha1(payload[i:i+piece]).digest() for i in range(0, len(payload), piece))
files = b''.join(b'd6:lengthi%de4:pathl%d:%see' % (len(data), len(name), name)
                 for name, data in [(b'a.bin', prefix), (b'b.bin', movie)])
info = b'd5:filesl%se4:name4:demo12:piece lengthi%de6:pieces%d:%se' % (files, piece, len(hashes), hashes)
Path('demo.torrent').write_bytes(b'd4:info' + info + b'e')
Path('hash').write_text(sha1(info).hexdigest())
for peer in ('seed', 'client'):
    folder = Path(peer, 'demo')
    folder.mkdir(parents=True)
    (folder / 'a.bin').write_bytes(prefix)
    data = bytearray(movie)
    if peer == 'client':
        data[6 * piece] ^= 1
    (folder / 'b.bin').write_bytes(data)
PY

hash=$(cat hash)
api=http://127.0.0.1:19081/api/v2/torrents
stream="$api/streamFile?hash=$hash&file=1"
original=seed/demo/b.bin

start_peer() {
    local name=$1 port=$2 peer_port=$3
    local url="http://127.0.0.1:$port/api/v2"
    mkdir -p "$name/qBittorrent/config"
    cat > "$name/qBittorrent/config/qBittorrent.conf" <<'CONFIG'
[WebUI]
Address=127.0.0.1
LocalHostAuth=false

[BitTorrent]
Session\InterfaceAddress=127.0.0.1
Session\DHTEnabled=false
Session\LSDEnabled=false
Session\PeXEnabled=false
CONFIG
    "$binary" --profile="$work/$name" --webui-port="$port" --torrenting-port="$peer_port" \
        --confirm-legal-notice > "$name.log" 2>&1 &
    pids+=("$!")
    curl -fsS --retry 8 --retry-connrefused --retry-delay 1 "$url/app/version"
    curl -fsS -F "savepath=$work/$name" -F contentLayout=Original -F stopped=false \
        -F torrents=@demo.torrent "$url/torrents/add"
    for _ in {1..100}; do
        if curl -fsS "$url/torrents/pieceStates?hash=$hash" | jq -e 'length == 13 and .[0] == 2 and .[12] == 2' >/dev/null &&
            curl -fsSI "$url/torrents/streamFile?hash=$hash&file=1" >/dev/null; then
            return
        fi
        sleep 0.2
    done
    return 1
}

start_peer client 19081 19181
curl -fsS "$api/pieceStates?hash=$hash" | jq -e '.[6] == 0'
test "$(curl -sS -o /dev/null -w '%{http_code}' "$api/downloadFile?hash=$hash&file=1")" = 409
curl -fsSI "$stream" | tr -d '\r' | grep -iq '^content-length: 3146505$'
test "$(curl -sS -o /dev/null -w '%{http_code}' -r 9999999- "$stream")" = 416
test "$(curl -sS -o /dev/null -w '%{http_code}' -H 'Range: bytes=3-1' "$stream")" = 400
curl -fsS -r -1024 "$stream" | cmp - <(tail -c 1024 "$original")
curl -fsS -r 0-299999 "$stream" | cmp - <(head -c 300000 "$original")

# Cancel a blocked seek, then have two readers wait for the missing piece.
status=0
curl -fsS --max-time 1 -r 1572864-1573887 "$stream" -o /dev/null || status=$?
test "$status" = 28
curl -fsS --max-time 45 -r 1572864-1573887 -D headers "$stream" -o seek &
reader=$!
curl -fsS --max-time 45 -r 1572864- "$stream" -o rest &
other=$!
start_peer seed 19082 19182
curl -fsS -d "hashes=$hash&peers=127.0.0.1:19182" "$api/addPeers"
wait "$reader"
wait "$other"
grep -q '^HTTP/1.1 206 ' headers
tr -d '\r' < headers | grep -iq '^content-range: bytes 1572864-1573887/3146505$'
cmp seek <(dd if="$original" bs=1024 skip=1536 count=1 status=none)
cmp rest <(tail -c +1572865 "$original")
curl -fsS "$stream" | cmp - "$original"
for _ in {1..50}; do
    if curl -fsS "$api/info?hashes=$hash" | jq -e '.[0].state | IN("uploading", "stalledUP", "forcedUP")'; then
        exit 0
    fi
    sleep 0.2
done
exit 1
