#!/bin/sh
# As install.sh, but it asks about the other machine only when something is missing there.
exec sh "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/install.sh" --update
