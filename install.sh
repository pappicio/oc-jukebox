#!/bin/sh
# oc-jukebox: Creator 5 only (SoC or tunneled mode). No extra packages needed.
set -eu
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
[ -d /usr/data/opencreator ] || { echo "ERROR: oc-jukebox runs on the Creator 5"; exit 1; }
BIN="$SCRIPT_DIR/bin/oc-jukebox"
[ -f "$BIN" ] || { echo "ERROR: compiled daemon not found: $BIN (build it with make, see README)"; exit 1; }
"$BIN" --version >/dev/null || { echo "ERROR: $BIN does not run on this printer"; exit 1; }
# one Jukebox is enough: stop if the SBC has its own. An update only says it
sh "$SCRIPT_DIR/scripts/oc-side.sh" only oc-tunneled-jukebox "OpenCreator Jukebox" 8794 "${1:-}"
OC_PEER_OUT="$(mktemp 2>/dev/null || echo "/tmp/oc-peer.$$")"; export OC_PEER_OUT    # its answers, for the question below
# Other side (SoC / SBC), mDNS, API Server and Mode Monitor: asks, and installs only what is missing. Never fatal.
OC_PEER_KEEP=1 sh "$SCRIPT_DIR/scripts/oc-peer.sh" soc "${1:-}" || true
if [ "${1:-}" != --update ]; then
    # Songs and settings of an installation before this one: while the question is open they can be read from the page, as when the
    # plugin runs. If the answer is the SBC, the installer there copies them.
    OLD=""; HERE=1
    if [ -e "${OC_JUKEBOX_DATA:-/usr/data/opencreator/oc-jukebox-data}/songs" ]; then
        "$BIN" --dir "$SCRIPT_DIR" --port 8794 >/dev/null 2>&1 </dev/null &
        OLD=$!; sleep 1
    fi
    # here or on the SBC?
    OC_SBC_NOTE="The SBC has to stay on" \
        sh "$SCRIPT_DIR/scripts/oc-side.sh" choose oc-tunneled-jukebox "OpenCreator Jukebox" 8794 --any-size || HERE=0
    if [ -n "$OLD" ]; then kill "$OLD" 2>/dev/null || true; wait "$OLD" 2>/dev/null || true; fi
    [ "$HERE" = 1 ] || { rm -f "$OC_PEER_OUT"; exit 1; }
fi
rm -f "$OC_PEER_OUT"
IP="$(ip -4 -o addr show scope global 2>/dev/null | awk 'NR==1{split($4,a,"/"); print a[1]}')"
echo "OpenCreator Jukebox: http://${IP:-<printer>}:${OC_JUKEBOX_PORT:-8794}/"
