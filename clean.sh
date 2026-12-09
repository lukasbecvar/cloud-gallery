#!/bin/sh
set -eu
cd "$(dirname "$0")"
rm -rf build dist
echo "removed build/ and dist/"
if [ "${1:-}" = "--image" ]; then
    docker image rm -f "${IMAGE:-cloud-gallery-compiler}:linux" "${IMAGE:-cloud-gallery-compiler}:windows" "${IMAGE:-cloud-gallery-compiler}:android" 2>/dev/null; echo "removed the compiler images"
fi
