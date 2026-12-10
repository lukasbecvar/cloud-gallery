#!/bin/sh
set -eu
cd "$(dirname "$0")"
. ./scripts/lib.sh
cg_step "cleaning"
rm -rf build dist
cg_ok "removed build/ and dist/"
if [ "${1:-}" = "--image" ]; then
    docker image rm -f "${IMAGE:-cloud-gallery-compiler}:linux" "${IMAGE:-cloud-gallery-compiler}:windows" "${IMAGE:-cloud-gallery-compiler}:android" 2>/dev/null; cg_ok "removed the compiler images"
fi
cg_ok "clean finished in $(cg_elapsed)"
