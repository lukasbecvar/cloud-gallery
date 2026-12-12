# syntax=docker/dockerfile:1
# cloud-gallery compiler image
#
#   target "linux"    native Linux builds + AppImage/.deb/.rpm   (local builds: ./build.sh)
#   target "windows"  linux + MinGW-w64 cross compiler            (GitHub release)
#   target "android"  linux + Android SDK/NDK and JDK             (GitHub release)
#
# Each prefix /opt/deps/<target> holds static SDL3, Mbed TLS, libcurl, FFmpeg and dav1d; SQLite is compiled with the app from /opt/deps/src/sqlite.
#
# Ubuntu 22.04 on purpose: binaries need only glibc 2.35, so they run on Debian 12+,
# Fedora 36+, Ubuntu 22.04+ and similar.
FROM ubuntu:22.04 AS linux
ARG JOBS=2
ENV DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build pkg-config python3 ca-certificates \
        nasm meson libasound2-dev \
        wget xz-utils bzip2 unzip zip file squashfs-tools rpm \
        libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxfixes-dev libxtst-dev \
        libxkbcommon-dev libwayland-dev libwayland-bin wayland-protocols \
        libegl-dev libgl-dev libgles-dev libdbus-1-dev \
    && rm -rf /var/lib/apt/lists/*

# Third-party sources, pinned + sha256
WORKDIR /opt/deps/src
RUN <<EOF
set -e
get() { wget -q -O "$2" "$1"; echo "$3  $2" | sha256sum -c -; }
get https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-3.4.22.tar.gz sdl.tgz \
    60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427
get https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2 mbedtls.tbz \
    bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
get https://curl.se/download/curl-8.23.0.tar.xz curl.txz \
    8dadd7d2536a314f982ad05a651b713f426bf7d02cc2c76cffb9796f2218e6c5
get https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip sqlite.zip \
    c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782
get https://ffmpeg.org/releases/ffmpeg-8.1.4.tar.xz ffmpeg.txz \
    8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac
get https://downloads.videolan.org/pub/videolan/dav1d/1.5.5/dav1d-1.5.5.tar.xz dav1d.txz \
    ca96b1d0ba3f01f55de7231d775892b64994ba061aaeeaaa4f662a390b3abf9e
tar xzf sdl.tgz && mv SDL3-3.4.22 sdl
tar xjf mbedtls.tbz && mv mbedtls-3.6.8 mbedtls
tar xJf curl.txz && mv curl-8.23.0 curl
unzip -q sqlite.zip && mv sqlite-amalgamation-3550000 sqlite
tar xJf ffmpeg.txz && mv ffmpeg-8.1.4 ffmpeg
tar xJf dav1d.txz && mv dav1d-1.5.5 dav1d
rm -f *.tgz *.tbz *.txz *.zip
EOF

# cg-build-deps <target> [cmake args…]: static SDL3 + Mbed TLS + libcurl into /opt/deps/<target>
RUN cat > /usr/local/bin/cg-build-deps <<'EOF' && chmod 755 /usr/local/bin/cg-build-deps
#!/bin/sh
set -e
t=$1; shift; p=/opt/deps/$t
cd /opt/deps/src
common="-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$p -DCMAKE_POSITION_INDEPENDENT_CODE=ON"
cmake -S sdl -B /tmp/b-sdl-$t $common "$@" -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST_LIBRARY=OFF \
    -DSDL_EXAMPLES=OFF -DSDL_TESTS=OFF -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF \
    -DSDL_CAMERA=OFF -DSDL_SENSOR=OFF -DSDL_HIDAPI=OFF -DSDL_WAYLAND_LIBDECOR=OFF
nice -n 15 cmake --build /tmp/b-sdl-$t --parallel "$JOBS" && cmake --install /tmp/b-sdl-$t
# TLS handshakes run on many workers at once: the PSA keystore (TLS 1.3) is thread-safe only with threading on,
# without it parallel handshakes corrupt the heap; src/net/Http.cpp refuses to compile against a config without it
python3 mbedtls/scripts/config.py -f mbedtls/include/mbedtls/mbedtls_config.h set MBEDTLS_THREADING_C
python3 mbedtls/scripts/config.py -f mbedtls/include/mbedtls/mbedtls_config.h set MBEDTLS_THREADING_PTHREAD
cmake -S mbedtls -B /tmp/b-tls-$t $common "$@" -DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF \
    -DUSE_SHARED_MBEDTLS_LIBRARY=OFF -DUSE_STATIC_MBEDTLS_LIBRARY=ON -DMBEDTLS_FATAL_WARNINGS=OFF
nice -n 15 cmake --build /tmp/b-tls-$t --parallel "$JOBS" && cmake --install /tmp/b-tls-$t
cmake -S curl -B /tmp/b-curl-$t $common "$@" -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON \
    -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF \
    -DCURL_USE_MBEDTLS=ON -DCURL_USE_OPENSSL=OFF -DCURL_USE_SCHANNEL=OFF \
    -DMBEDTLS_INCLUDE_DIR=$p/include -DMBEDTLS_LIBRARY=$p/lib/libmbedtls.a \
    -DMBEDX509_LIBRARY=$p/lib/libmbedx509.a -DMBEDCRYPTO_LIBRARY=$p/lib/libmbedcrypto.a \
    -DHTTP_ONLY=ON -DCURL_DISABLE_LDAP=ON -DUSE_LIBIDN2=OFF -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF \
    -DCURL_ZLIB=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DUSE_NGHTTP2=OFF -DENABLE_UNIX_SOCKETS=OFF \
    -DCURL_CA_BUNDLE=none -DCURL_CA_PATH=none
nice -n 15 cmake --build /tmp/b-curl-$t --parallel "$JOBS" && cmake --install /tmp/b-curl-$t

# dav1d (AV1) and FFmpeg (demuxing, decoding, scaling and audio conversion) for the video player.
# Both are static and LGPL-compatible; the build is reduced to the gallery formats and codecs.
media_flags="-Denable_tools=false -Denable_tests=false -Denable_examples=false -Denable_docs=false -Dbitdepths=8,16"
case $t in
windows)
    cat > /tmp/meson-$t.ini <<'MESON'
[binaries]
c = 'x86_64-w64-mingw32-gcc-posix'
ar = 'x86_64-w64-mingw32-ar'
strip = 'x86_64-w64-mingw32-strip'
windres = 'x86_64-w64-mingw32-windres'
[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
[properties]
needs_exe_wrapper = true
MESON
    meson setup /tmp/b-dav1d-$t dav1d --prefix=$p --libdir=lib --default-library=static \
        --buildtype=release $media_flags --cross-file /tmp/meson-$t.ini
    ;;
android)
    ndk=$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64
    cat > /tmp/meson-$t.ini <<MESON
[binaries]
c = '$ndk/bin/aarch64-linux-android28-clang'
ar = '$ndk/bin/llvm-ar'
strip = '$ndk/bin/llvm-strip'
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
[properties]
needs_exe_wrapper = true
MESON
    meson setup /tmp/b-dav1d-$t dav1d --prefix=$p --libdir=lib --default-library=static \
        --buildtype=release $media_flags --cross-file /tmp/meson-$t.ini
    ;;
*)
    meson setup /tmp/b-dav1d-$t dav1d --prefix=$p --libdir=lib --default-library=static \
        --buildtype=release $media_flags
    ;;
esac
nice -n 15 ninja -C /tmp/b-dav1d-$t && ninja -C /tmp/b-dav1d-$t install

case $t in
windows)
    ffcross="--enable-cross-compile --target-os=mingw32 --arch=x86_64 \
        --cc=x86_64-w64-mingw32-gcc-posix --cxx=x86_64-w64-mingw32-g++-posix \
        --ar=x86_64-w64-mingw32-ar --ranlib=x86_64-w64-mingw32-ranlib \
        --strip=x86_64-w64-mingw32-strip --windres=x86_64-w64-mingw32-windres"
    ;;
android)
    ndk=$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64
    ffcross="--enable-cross-compile --target-os=android --arch=aarch64 \
        --cc=$ndk/bin/aarch64-linux-android28-clang --cxx=$ndk/bin/aarch64-linux-android28-clang++ \
        --ar=$ndk/bin/llvm-ar --ranlib=$ndk/bin/llvm-ranlib --strip=$ndk/bin/llvm-strip \
        --sysroot=$ndk/sysroot --extra-cflags=-fPIC"
    ;;
*)
    ffcross=""
    ;;
esac
mkdir -p /tmp/b-ffmpeg-$t
cd /tmp/b-ffmpeg-$t
PKG_CONFIG_PATH=$p/lib/pkgconfig /opt/deps/src/ffmpeg/configure $ffcross --prefix=$p \
    --enable-static --disable-shared --enable-pic --disable-programs --disable-doc \
    --disable-avdevice --disable-avfilter --disable-network --disable-autodetect --disable-everything \
    --enable-swscale --enable-swresample --enable-libdav1d \
    --enable-protocol=file,pipe \
    --enable-demuxer=mov,matroska,avi,asf,flv,mpegts,mpeg,ogg,mp3,wav,flac,aac \
    --enable-decoder=h264,hevc,mpeg4,mpeg2video,vc1,wmv3,vp8,vp9,av1,libdav1d,theora,mjpeg,aac,mp3,opus,vorbis,flac,alac,ac3,eac3,dts,truehd,mp2,pcm_s16le,pcm_s24le,pcm_f32le \
    --enable-parser=h264,hevc,av1,mpeg4video,mpegvideo,vp8,vp9,aac,aac_latm,mpegaudio,opus,vorbis,flac,ac3,dca,mlp
nice -n 15 make -j"$JOBS" && make install
cd /opt/deps/src
rm -rf /tmp/b-*-$t /tmp/meson-$t.ini
chmod -R a+rX $p
EOF

ENV JOBS=${JOBS}
RUN cg-build-deps linux

# AppImage runtime: only concatenated in front of the squashfs image, never executed.
ARG APPIMAGE_RUNTIME=https://github.com/AppImage/type2-runtime/releases/download/continuous/runtime-x86_64
RUN mkdir -p /opt/appimage && wget -q -O /opt/appimage/runtime-x86_64 "${APPIMAGE_RUNTIME}" \
    && sha256sum /opt/appimage/runtime-x86_64 > /opt/appimage/runtime-x86_64.sha256 \
    && chmod -R a+rX /opt/appimage /opt/deps/src

WORKDIR /src

# windows builder
FROM linux AS windows

RUN apt-get update && apt-get install -y --no-install-recommends g++-mingw-w64-x86-64-posix gcc-mingw-w64-x86-64-posix binutils-mingw-w64-x86-64 \
    && rm -rf /var/lib/apt/lists/*
COPY cmake/toolchain-mingw64.cmake /opt/toolchain-mingw64.cmake
RUN cg-build-deps windows -DCMAKE_TOOLCHAIN_FILE=/opt/toolchain-mingw64.cmake
WORKDIR /src

# android builder
FROM linux AS android

RUN apt-get update && apt-get install -y --no-install-recommends openjdk-17-jdk-headless && rm -rf /var/lib/apt/lists/*
ARG CMDLINE_TOOLS=17093898
ARG NDK_VERSION=27.2.12479018
ENV ANDROID_SDK_ROOT=/opt/android-sdk ANDROID_NDK_ROOT=/opt/android-sdk/ndk/${NDK_VERSION} JAVA_HOME=/usr/lib/jvm/java-17-openjdk-amd64
RUN mkdir -p ${ANDROID_SDK_ROOT}/cmdline-tools \
    && wget -q https://dl.google.com/android/repository/commandlinetools-linux-${CMDLINE_TOOLS}_latest.zip -O /tmp/clt.zip \
    && unzip -q /tmp/clt.zip -d ${ANDROID_SDK_ROOT}/cmdline-tools \
    && mv ${ANDROID_SDK_ROOT}/cmdline-tools/cmdline-tools ${ANDROID_SDK_ROOT}/cmdline-tools/latest && rm /tmp/clt.zip \
    && yes | ${ANDROID_SDK_ROOT}/cmdline-tools/latest/bin/sdkmanager --licenses >/dev/null \
    && ${ANDROID_SDK_ROOT}/cmdline-tools/latest/bin/sdkmanager --install "platforms;android-35" "build-tools;35.0.1" "ndk;${NDK_VERSION}" >/dev/null \
    && chmod -R a+rX ${ANDROID_SDK_ROOT}

# (same layer as the install: the builds run as the calling user, not root, and must be able to run the NDK tools)
RUN cg-build-deps android -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DANDROID_STL=c++_static

WORKDIR /src
