#!/bin/sh
# Starts Cloud Gallery (native Linux build)
# Extra arguments go to the app, e.g.  ./start.sh --data-dir ~/cloud-gallery-test
set -eu
cd "$(dirname "$0")"
[ -x dist/cloud-gallery ] || ./build.sh
exec ./dist/cloud-gallery "$@"
