#!/bin/sh
# The daemon is stopped by oc-plugin. Songs and settings stay in the data folder.
SCREEN_CMD=/usr/data/opencreator/bridge/cmd/oc-happyscreen      # its page on the touchscreen
[ ! -x "$SCREEN_CMD" ] || "$SCREEN_CMD" --own remove oc-jukebox || true
echo "oc-jukebox removed. Songs and settings are kept in /usr/data/opencreator/oc-jukebox-data/"
