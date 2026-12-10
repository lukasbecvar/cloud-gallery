#!/bin/sh
# cloud-gallery builder everything runs inside the compiler image (Dockerfile)
#
#   ./build.sh            native Linux build for this machine  -> dist/cloud-gallery
#   ./build.sh test       unit tests
#   ./build.sh appimage   dist/CloudGallery-<ver>-x86_64.AppImage
#   ./build.sh deb        dist/cloud-gallery_<ver>_amd64.deb          (Debian / Ubuntu)
#   ./build.sh rpm        dist/cloud-gallery-<ver>-1.x86_64.rpm       (Fedora / openSUSE / RHEL)
#   ./build.sh windows    dist/CloudGallery-<ver>-windows-x64.exe     (static; uses the "windows" image)
#   ./build.sh android    dist/CloudGallery-<ver>-android-arm64.apk   (uses the "android" image)
#   ./build.sh release    tests + all of the above + SHA256SUMS       (what the GitHub release runs)
#   ./build.sh image      (re)build the local compiler image (Linux only; "image windows|android" for the others)
#
# Environment:
#   JOBS=2 CPUS=1.5 MEM=4g   resource limits (defaults keep the machine usable)
#   VERSION=1.2.0            version for the app and packages (default: CMakeLists.txt)
#   ANDROID_KEYSTORE=path ANDROID_KEYSTORE_PASSWORD=… ANDROID_KEY_ALIAS=…   release signing key
#                            (default: a local key generated once in build/android-keystore.jks)
set -eu
cd "$(dirname "$0")"
. ./scripts/lib.sh
IMAGE=${IMAGE:-cloud-gallery-compiler}
JOBS=${JOBS:-2}
VERSION=${VERSION:-$(sed -n 's/^project(CloudGallery VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)}

# inside the container
if [ "${1:-}" = "--inside" ]; then
    shift
    mkdir -p dist build
    build_dir() { nice -n 19 cmake --build "$1" --parallel "$JOBS" ${2:+--target "$2"}; }
    configure_linux() {
        cmake -S . -B build/linux -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release -DCG_VERSION="$VERSION" >/dev/null
    }
    linux_binary() {
        configure_linux
        build_dir build/linux cloud-gallery
        build_dir build/linux cg-icongen
        strip --strip-unneeded -o dist/cloud-gallery build/linux/cloud-gallery
        chmod 755 dist/cloud-gallery
    }
    icongen() { build/linux/cg-icongen assets/icons/app.svg "$@"; }
    install_tree() {
        install -Dm755 dist/cloud-gallery "$1/usr/bin/cloud-gallery"
        install -Dm644 packaging/cloud-gallery.desktop "$1/usr/share/applications/cloud-gallery.desktop"
        install -Dm644 assets/icons/app.svg "$1/usr/share/icons/hicolor/scalable/apps/cloud-gallery.svg"
        for s in 48 128 256 512; do
            mkdir -p "$1/usr/share/icons/hicolor/${s}x${s}/apps"
            icongen png "$s" "$1/usr/share/icons/hicolor/${s}x${s}/apps/cloud-gallery.png"
        done
        install -Dm644 README.MD "$1/usr/share/doc/cloud-gallery/README.MD"
        install -Dm644 LICENSE "$1/usr/share/licenses/cloud-gallery/LICENSE"
    }

    for target in "$@"; do
    cg_mark step "$target ($VERSION)"
    case "$target" in
    native)
        linux_binary
        ;;
    test)
        configure_linux
        build_dir build/linux cg_tests
        ctest --test-dir build/linux --output-on-failure
        ;;
    appimage)
        [ -x dist/cloud-gallery ] || linux_binary
        ad=build/AppDir; rm -rf "$ad"
        install_tree "$ad"
        ln -s usr/bin/cloud-gallery "$ad/AppRun"
        cp packaging/cloud-gallery.desktop "$ad/cloud-gallery.desktop"
        icongen png 256 "$ad/cloud-gallery.png"
        ln -s cloud-gallery.png "$ad/.DirIcon"
        rm -f build/app.squashfs
        mksquashfs "$ad" build/app.squashfs -root-owned -noappend -quiet -processors "$JOBS"
        out="dist/CloudGallery-$VERSION-x86_64.AppImage"
        cat /opt/appimage/runtime-x86_64 build/app.squashfs > "$out"
        chmod 755 "$out"
        ;;
    deb)
        [ -x dist/cloud-gallery ] || linux_binary
        root=build/deb/cloud-gallery; rm -rf build/deb
        install_tree "$root"
        mkdir -p "$root/DEBIAN"
        size=$(du -sk "$root/usr" | cut -f1)
        sed -e "s/@VERSION@/$VERSION/" -e "s/@SIZE@/$size/" packaging/debian/control > "$root/DEBIAN/control"
        dpkg-deb --root-owner-group -Zxz --build "$root" "dist/cloud-gallery_${VERSION}_amd64.deb" >/dev/null
        ;;
    rpm)
        [ -x dist/cloud-gallery ] || linux_binary
        top="$PWD/build/rpm"; rm -rf "$top"; mkdir -p "$top/SOURCES"
        install_tree "$top/SOURCES/root"
        rpmbuild -bb --quiet --define "_topdir $top" --define "cg_version $VERSION" --define "cg_root $top/SOURCES/root" packaging/fedora/cloud-gallery.spec
        cp "$top"/RPMS/x86_64/cloud-gallery-"$VERSION"-1.x86_64.rpm dist/
        ;;
    windows)
        [ -x build/linux/cg-icongen ] || { configure_linux; build_dir build/linux cg-icongen; }
        mkdir -p build/windows-res
        icongen ico build/windows-res/cloud-gallery.ico
        printf 'IDI_ICON1 ICON "cloud-gallery.ico"\n' > build/windows-res/cloud-gallery.rc
        cmake -S . -B build/windows -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release -DCG_VERSION="$VERSION" -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-mingw64.cmake -DCG_BUILD_TESTS=OFF -DCG_WIN_RC="$PWD/build/windows-res/cloud-gallery.rc" >/dev/null
        build_dir build/windows cloud-gallery
        x86_64-w64-mingw32-strip --strip-unneeded -o "dist/CloudGallery-$VERSION-windows-x64.exe" build/windows/cloud-gallery.exe
        ;;
    android)
        [ -x build/linux/cg-icongen ] || { configure_linux; build_dir build/linux cg-icongen; }
        cmake -S . -B build/android -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release -DCG_VERSION="$VERSION" -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DANDROID_STL=c++_static -DCG_BUILD_TESTS=OFF >/dev/null
        build_dir build/android main
        p=build/apk; rm -rf "$p"; mkdir -p "$p/java/app/cloudgallery" "$p/classes" "$p/lib/arm64-v8a"
        aj="$ANDROID_SDK_ROOT/platforms/android-35/android.jar"
        bt="$ANDROID_SDK_ROOT/build-tools/35.0.1"
        cp -r /opt/deps/src/sdl/android-project/app/src/main/java/org "$p/java/"
        cp packaging/android/CloudGalleryActivity.java "$p/java/app/cloudgallery/"
        for d in mdpi:48 hdpi:72 xhdpi:96 xxhdpi:144 xxxhdpi:192; do
            mkdir -p "$p/res/mipmap-${d%%:*}"
            icongen png "${d##*:}" "$p/res/mipmap-${d%%:*}/ic_launcher.png"
        done
        code=$(echo "$VERSION" | awk -F. '{ printf "%d", $1 * 10000 + $2 * 100 + $3 }')
        sed -e "s/@VERSION@/$VERSION/" -e "s/@VERSION_CODE@/$code/" packaging/android/AndroidManifest.xml > "$p/AndroidManifest.xml"
        nice -n 19 javac -nowarn -Xlint:none -source 11 -target 11 -encoding UTF-8 -classpath "$aj" -d "$p/classes" $(find "$p/java" -name '*.java') 2>&1 | grep -v -e '^warning' -e '^Note' -e 'warning$' || true
        nice -n 19 "$bt/d8" --release --min-api 28 --lib "$aj" --output "$p" $(find "$p/classes" -name '*.class')
        "$bt/aapt2" compile --dir "$p/res" -o "$p/res.zip"
        "$bt/aapt2" link -o "$p/base.apk" -I "$aj" --manifest "$p/AndroidManifest.xml" -R "$p/res.zip" --min-sdk-version 28 --target-sdk-version 35
        cp build/android/libmain.so "$p/lib/arm64-v8a/"
        "$ANDROID_NDK_ROOT"/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip --strip-unneeded "$p/lib/arm64-v8a/libmain.so"
        (cd "$p" && cp base.apk unsigned.apk && zip -q unsigned.apk classes.dex && zip -q -0 -r unsigned.apk lib)
        "$bt/zipalign" -p -f 4 "$p/unsigned.apk" "$p/aligned.apk"
        ks=${ANDROID_KEYSTORE:-build/android-keystore.jks}
        pass=${ANDROID_KEYSTORE_PASSWORD:-cloud-gallery}
        alias=${ANDROID_KEY_ALIAS:-cloudgallery}
        [ -f "$ks" ] || keytool -genkeypair -keystore "$ks" -storepass "$pass" -keypass "$pass" -alias "$alias" -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Cloud Gallery" >/dev/null 2>&1
        out="dist/CloudGallery-$VERSION-android-arm64.apk"
        "$bt/apksigner" sign --ks "$ks" --ks-pass "pass:$pass" --ks-key-alias "$alias" --out "$out" "$p/aligned.apk"
        rm -f "$out.idsig"
        ;;
    checksums)
        (cd dist && rm -f SHA256SUMS && sha256sum -- * > SHA256SUMS)
        ;;
    *)
        cg_error "unknown target $target"
        exit 2
        ;;
    esac
    cg_mark ok "$target"
    done
    exit 0
fi

# on the host
# local targets use the small "linux" image; windows and android have their own (used by the GitHub release)
image() {   # $1 = linux | windows | android
    cg_step "compiler image $IMAGE:$1 (JOBS=$JOBS)"
    cg_stream "docker build $IMAGE:$1" nice -n 15 docker build --target "$1" --build-arg JOBS="$JOBS" -t "$IMAGE:$1" .
    cg_ok "compiler image $IMAGE:$1"
}
run() { # $1 = image flavour, rest = targets
    flavour=$1; shift
    if ! docker image inspect "$IMAGE:$flavour" >/dev/null 2>&1; then
        cg_warn "compiler image $IMAGE:$flavour is missing; building it first (takes a few minutes)"
        image "$flavour"
    fi
    # docker refuses --cpus above the machine's CPU count (e.g. 2-CPU CI runners): cap it
    cpus=$(awk -v want="${CPUS:-1.5}" -v have="$(nproc)" 'BEGIN { print (want + 0 > have + 0) ? have : want }')
    [ "$cpus" = "${CPUS:-1.5}" ] || cg_warn "CPUS=${CPUS:-1.5} is more than this machine has; using $cpus"
    cg_info "${CG_DIM}limits: JOBS=$JOBS CPUS=$cpus MEM=${MEM:-4g} · image $IMAGE:$flavour${CG_RESET}"
    cg_stream "build $*" docker run --rm --init --cpus="$cpus" --memory="${MEM:-4g}" -u "$(id -u):$(id -g)" \
        -e HOME=/tmp -e JOBS="$JOBS" -e VERSION="$VERSION" -e CG_MARKERS=1 \
        -e ANDROID_KEYSTORE -e ANDROID_KEYSTORE_PASSWORD -e ANDROID_KEY_ALIAS \
        -v "$PWD":/src -w /src "$IMAGE:$flavour" ./build.sh --inside "$@"
}
summary() { # $1 = exit status; runs on exit for build targets
    echo
    if [ "$1" -eq 0 ]; then
        cg_ok "${CG_BOLD}$target finished${CG_RESET} in $(cg_elapsed) (version $VERSION)"
        if [ -f "$stamp" ]; then
            find dist -maxdepth 1 -type f -newer "$stamp" 2>/dev/null | sort | while IFS= read -r f; do
                cg_info "$f  ($(du -h "$f" | cut -f1))"
            done
        fi
        [ "$target" != test ] || cg_info "unit tests passed"
        [ "$target" != native ] || cg_info "start it with ./start.sh"
    else
        cg_error "$target failed (exit $1) after $(cg_elapsed)"
        [ -z "$CG_GHA" ] || printf '::error::./build.sh %s failed (exit %s)\n' "$target" "$1"
    fi
    rm -f "$stamp"
}

target=${1:-native}
case "$target" in
image | native | test | appimage | deb | rpm | windows | android | release)
    stamp=$(mktemp)
    trap 'rc=$?; summary "$rc"; exit "$rc"' EXIT
    ;;
esac
case "$target" in
image) image "${2:-linux}" ;;
native) run linux native ;;
test | appimage | deb | rpm) run linux "$target" ;;
windows | android) run "$target" "$target" ;;
release)
    rm -rf dist
    # one step per line: under "set -e" a failing step ends the script with its status (an && chain would not)
    run linux test native appimage deb rpm
    run windows windows
    run android android
    run linux checksums
    ls -lh dist/
    ;;
-h | --help | help) sed -n '2,21p' "$0" ;;
*) sed -n '2,21p' "$0"; cg_error "unknown target $target"; exit 2 ;;
esac
