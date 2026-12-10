#!/bin/sh
# Starts Cloud Gallery (native Linux build)
# Extra arguments go to the app, e.g.  ./start.sh --data-dir ~/cloud-gallery-test
set -eu
cd "$(dirname "$0")"
. ./scripts/lib.sh
if [ ! -x dist/cloud-gallery ]; then
    cg_warn "dist/cloud-gallery is missing; building it first"
    ./build.sh
fi
cg_step "starting Cloud Gallery${*:+ ($*)}"
exec ./dist/cloud-gallery "$@"
