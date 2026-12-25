#!/usr/bin/env bash
# Build the third-party native dependencies for the Android port.
#
#   bash android/build-deps.sh [abi...]        (default: arm64-v8a armeabi-v7a)
#
# Results land in android/thirdparty/<abi>/ and are picked up by
# android/CMakeLists.txt.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ANDROID_DIR="$ROOT/android"
SRC_DIR="$ANDROID_DIR/thirdparty/src"
OUT_DIR="$ANDROID_DIR/thirdparty"
NDK="${ANDROID_NDK_ROOT:-C:/dx/android-sdk/ndk/26.1.10909125}"
TOOLCHAIN="$NDK/build/cmake/android.toolchain.cmake"
API_LEVEL=23
JOBS="${JOBS:-$(nproc)}"
GH_PROXY="${GH_PROXY:-https://ghproxy.net/}"

# MSYS2: make sure the mingw64 toolchain (cmake/ninja/gcc) is reachable even
# when this script is started from the plain MSYS shell.
if [ -d /mingw64/bin ]; then
    export PATH="/mingw64/bin:$PATH"
fi

MBEDTLS_VER=3.6.1
LIBSSH2_VER=1.11.1
LIBSMB2_VER=6.2
PDFIUM_TAG=chromium%2F6872

mkdir -p "$SRC_DIR" "$OUT_DIR"

fetch() { # url outfile
    local url="$1" out="$2"
    if [ -s "$out" ]; then return; fi
    # GitHub release downloads are often reset from mainland networks; the
    # proxy prefix (override with GH_PROXY=) makes this reliable.
    local candidates=("$url")
    case "$url" in
        https://github.com/*) candidates=("${GH_PROXY}${url}" "$url") ;;
    esac
    local c
    for c in "${candidates[@]}"; do
        echo "==> downloading $out"
        if curl -fL --retry 2 --connect-timeout 20 -o "$out.part" "$c"; then
            mv "$out.part" "$out"
            return
        fi
        rm -f "$out.part"
    done
    echo "!! download failed: $url" >&2
    return 1
}

abi_to_triple() {
    case "$1" in
        arm64-v8a)   echo "aarch64-linux-android" ;;
        armeabi-v7a) echo "armv7a-linux-androideabi" ;;
        *) echo "unsupported abi: $1" >&2; exit 1 ;;
    esac
}

build_abi() {
    local ABI="$1"
    local PREFIX="$OUT_DIR/$ABI"
    local BUILD="$OUT_DIR/build/$ABI"
    mkdir -p "$PREFIX" "$BUILD"

    echo "=============================================================="
    echo "==> $ABI  (prefix $PREFIX)"
    echo "=============================================================="

    # ---------------- mbedTLS (crypto backend for libssh2) ----------------
    if [ ! -f "$PREFIX/lib/libmbedcrypto.a" ]; then
        local SRC="$SRC_DIR/mbedtls-$MBEDTLS_VER"
        if [ ! -d "$SRC" ]; then
            fetch "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$MBEDTLS_VER/mbedtls-$MBEDTLS_VER.tar.bz2" \
                  "$SRC_DIR/mbedtls.tar.bz2"
            tar -xf "$SRC_DIR/mbedtls.tar.bz2" -C "$SRC_DIR"
        fi
        cmake -S "$SRC" -B "$BUILD/mbedtls" -G Ninja \
            -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
            -DANDROID_ABI="$ABI" -DANDROID_PLATFORM="android-$API_LEVEL" \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="$PREFIX" \
            -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF \
            -DUSE_SHARED_MBEDTLS_LIBRARY=OFF -DUSE_STATIC_MBEDTLS_LIBRARY=ON
        cmake --build "$BUILD/mbedtls" -j "$JOBS"
        cmake --install "$BUILD/mbedtls"
    fi

    # ---------------- libssh2 (SSH client, mbedTLS backend) ----------------
    if [ ! -f "$PREFIX/lib/libssh2.a" ]; then
        local SRC="$SRC_DIR/libssh2-$LIBSSH2_VER"
        if [ ! -d "$SRC" ]; then
            fetch "https://github.com/libssh2/libssh2/releases/download/libssh2-$LIBSSH2_VER/libssh2-$LIBSSH2_VER.tar.gz" \
                  "$SRC_DIR/libssh2.tar.gz"
            tar -xf "$SRC_DIR/libssh2.tar.gz" -C "$SRC_DIR"
        fi
        cmake -S "$SRC" -B "$BUILD/libssh2" -G Ninja \
            -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
            -DANDROID_ABI="$ABI" -DANDROID_PLATFORM="android-$API_LEVEL" \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="$PREFIX" \
            -DCRYPTO_BACKEND=mbedTLS \
            -DMBEDTLS_INCLUDE_DIR="$SRC_DIR/mbedtls-$MBEDTLS_VER/include" \
            -DMBEDCRYPTO_LIBRARY="$PREFIX/lib/libmbedcrypto.a" \
            -DMBEDTLS_LIBRARY="$PREFIX/lib/libmbedtls.a" \
            -DMBEDX509_LIBRARY="$PREFIX/lib/libmbedx509.a" \
            -DBUILD_SHARED_LIBS=OFF \
            -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF
        cmake --build "$BUILD/libssh2" -j "$JOBS"
        cmake --install "$BUILD/libssh2"
    fi

    # ---------------- libsmb2 (SMB2/3 client for Shared Folders) ----------------
    if [ ! -f "$PREFIX/lib/libsmb2.a" ]; then
        local SRC="$SRC_DIR/libsmb2-libsmb2-$LIBSMB2_VER"
        if [ ! -d "$SRC" ]; then
            fetch "https://github.com/sahlberg/libsmb2/archive/refs/tags/libsmb2-$LIBSMB2_VER.tar.gz" \
                  "$SRC_DIR/libsmb2.tar.gz" || true
            if [ -s "$SRC_DIR/libsmb2.tar.gz" ]; then
                tar -xf "$SRC_DIR/libsmb2.tar.gz" -C "$SRC_DIR" || true
            fi
        fi
        if [ -d "$SRC" ]; then
            cmake -S "$SRC" -B "$BUILD/libsmb2" -G Ninja \
                -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
                -DANDROID_ABI="$ABI" -DANDROID_PLATFORM="android-$API_LEVEL" \
                -DCMAKE_BUILD_TYPE=Release \
                -DCMAKE_INSTALL_PREFIX="$PREFIX" \
                -DBUILD_SHARED_LIBS=OFF \
                -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF \
                -DENABLE_LIBKRB5=OFF -DENABLE_GSSAPI=OFF -DENABLE_DAEMON=OFF \
                -DENABLE_SMB1=ON -DENABLE_SMB2=ON \
                -DUSE_PRIVATE_KRB5=OFF
            cmake --build "$BUILD/libsmb2" -j "$JOBS"
            cmake --install "$BUILD/libsmb2"
        else
            echo "!! libsmb2 source unavailable - SMB will report unsupported"
        fi
    fi

    # ---------------- PDFium (PDF rasteriser) ----------------
    if [ ! -f "$PREFIX/lib/libpdfium.so" ]; then
        local ASSET
        case "$ABI" in
            arm64-v8a)   ASSET="pdfium-android-arm64.tgz" ;;
            armeabi-v7a) ASSET="pdfium-android-arm.tgz" ;;
        esac
        fetch "https://github.com/bblanchon/pdfium-binaries/releases/latest/download/$ASSET" \
              "$SRC_DIR/$ASSET"
        mkdir -p "$PREFIX/lib"
        tar -xzf "$SRC_DIR/$ASSET" -C "$PREFIX"
    fi
}

ABIS=("$@")
if [ ${#ABIS[@]} -eq 0 ]; then
    ABIS=(arm64-v8a armeabi-v7a)
fi
for abi in "${ABIS[@]}"; do
    build_abi "$abi"
done
echo "==> dependencies ready in $OUT_DIR"
