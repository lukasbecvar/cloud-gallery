#!/bin/sh
# Starts Cloud Gallery (native Linux build)
# Extra arguments go to the app, e.g.  ./start.sh --data-dir ~/cloud-gallery-test
set -eu
cd "$(dirname "$0")"
. ./scripts/lib.sh
if [ ! -x dist/cloud-gallery ]; then
    cg_warn "dist/cloud-gallery is missing; building it first"
    ./build.sh
elif [ -n "$(find CMakeLists.txt cmake src assets third_party -newer dist/cloud-gallery | head -n 1)" ]; then
    cg_warn "the sources are newer than dist/cloud-gallery; building it again"
    ./build.sh
fi
cg_step "starting Cloud Gallery${*:+ ($*)}"
exec ./dist/cloud-gallery "$@"
