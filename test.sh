#!/bin/sh
# cloud-gallery unit tests: builds only what cg_tests needs and runs it offline in the compiler image
#
#   ./test.sh                      all tests
#   ./test.sh -tc="*video*"        doctest options, e.g. a test case filter
#   ./test.sh -ltc                 list the test cases
#
# Environment:
#   JOBS=2 CPUS=1.5 MEM=4g   resource limits (defaults keep the machine usable)
set -eu
cd "$(dirname "$0")"
. ./scripts/lib.sh
IMAGE=${IMAGE:-cloud-gallery-compiler}
JOBS=${JOBS:-2}
VERSION=${VERSION:-$(sed -n 's/^project(CloudGallery VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)}

# inside the container
if [ "${1:-}" = "--inside" ]; then
    shift
    cg_mark step "build cg_tests"
    cmake -S . -B build/linux -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release -DCG_VERSION="$VERSION" >/dev/null
    nice -n 19 cmake --build build/linux --parallel "$JOBS" --target cg_tests
    cg_mark step "run cg_tests${*:+ $*}"
    nice -n 19 build/linux/cg_tests "$@"
    exit 0
fi

# on the host
if ! docker image inspect "$IMAGE:linux" >/dev/null 2>&1; then
    cg_warn "compiler image $IMAGE:linux is missing; building it first (takes a few minutes)"
    ./build.sh image linux
fi
# docker refuses --cpus above the machine's CPU count
cpus=$(awk -v want="${CPUS:-1.5}" -v have="$(nproc)" 'BEGIN { print (want + 0 > have + 0) ? have : want }')
cg_step "unit tests (offline)"
cg_info "${CG_DIM}limits: JOBS=$JOBS CPUS=$cpus MEM=${MEM:-4g} · no network · image $IMAGE:linux${CG_RESET}"
# no network: tests must never reach a real host
if cg_stream "tests" docker run --rm --init --network none --cpus="$cpus" --memory="${MEM:-4g}" -u "$(id -u):$(id -g)" \
    -e HOME=/tmp -e JOBS="$JOBS" -e VERSION="$VERSION" -e CG_MARKERS=1 \
    -v "$PWD":/src -w /src "$IMAGE:linux" ./test.sh --inside "$@"; then
    cg_ok "${CG_BOLD}tests passed${CG_RESET} in $(cg_elapsed)"
else
    rc=$?
    cg_error "tests failed (exit $rc) after $(cg_elapsed)"
    exit "$rc"
fi
