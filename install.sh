#!/bin/sh
# oc-jukebox: Creator 5 only (SoC or tunneled mode). No extra packages needed.
set -eu
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
[ -d /usr/data/opencreator ] || { echo "ERROR: oc-jukebox runs on the Creator 5"; exit 1; }
# Other side (SoC / SBC), mDNS, API Server and Mode Monitor: asks, and installs only what is missing. Never fatal.
sh "$SCRIPT_DIR/scripts/oc-peer.sh" soc "${1:-}" || true
BIN="$SCRIPT_DIR/bin/oc-jukebox"
[ -f "$BIN" ] || { echo "ERROR: compiled daemon not found: $BIN (build it with make, see README)"; exit 1; }
# already 755 in the repo; only for copies that lost it (scp, Windows)
for f in "$BIN" "$SCRIPT_DIR/bin/oc-jukebox-service.sh"; do [ -x "$f" ] || chmod 755 "$f"; done
"$BIN" --version >/dev/null || { echo "ERROR: $BIN does not run on this printer"; exit 1; }
IP="$(ip -4 -o addr show scope global 2>/dev/null | awk 'NR==1{split($4,a,"/"); print a[1]}')"
echo "OpenCreator Jukebox: http://${IP:-<printer>}:${OC_JUKEBOX_PORT:-8794}/"
