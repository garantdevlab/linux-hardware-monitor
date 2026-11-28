#!/bin/sh
# Compatibility entry point: all inputs now come from the pinned source recipe.
# The former base.deb/overlay.deb positional interface is intentionally retired.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec python3 -B "$here/../universal/build.py" "$@"
