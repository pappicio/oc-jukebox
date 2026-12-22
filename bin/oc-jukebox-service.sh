#!/bin/sh
# Started by oc-plugin: runs the compiled daemon in the foreground.
BASE="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
BIN="$BASE/bin/oc-jukebox"
[ -f "$BIN" ] && [ ! -x "$BIN" ] && chmod 755 "$BIN" 2>/dev/null
[ -x "$BIN" ] || { echo "ERROR: $BIN not found. Build it with make and copy it into bin/." >&2; exit 1; }
exec "$BIN" --dir "$BASE" --port "${OC_JUKEBOX_PORT:-8794}"
