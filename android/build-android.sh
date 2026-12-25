#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# Build the Android / Android TV APKs of Terminal++.
#
#   bash android/build-android.sh                 # phone + tv, both ABIs
#   bash android/build-android.sh phone arm64-v8a # one combination
#
# Requirements (override with the matching environment variable):
#   QT_ANDROID_DIR   Qt for Android 6.7.3 (default C:/Qt/6.7.3)
#   QT_HOST_PATH     desktop Qt 6.7.3 for the host tools (default .../mingw_64)
#   ANDROID_SDK_ROOT default C:/dx/android-sdk
#   ANDROID_NDK_ROOT default $ANDROID_SDK_ROOT/ndk/26.1.10909125
#   JAVA_HOME        JDK 17
#   GRADLE_HOME      Gradle 8.3
#
# Native third-party libraries (libssh2/mbedTLS/libsmb2/PDFium) are produced by
# android/build-deps.sh and read from android/thirdparty/<abi>/.
# ---------------------------------------------------------------------------
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ANDROID_DIR="$ROOT/android"
DIST="$ROOT/dist/android"

QT_VER="${QT_VER:-6.7.3}"
QT_BASE="${QT_BASE:-C:/Qt}"
QT_HOST_PATH="${QT_HOST_PATH:-$QT_BASE/$QT_VER/mingw_64}"
ANDROID_SDK_ROOT="${ANDROID_SDK_ROOT:-C:/dx/android-sdk}"
ANDROID_NDK_ROOT="${ANDROID_NDK_ROOT:-$ANDROID_SDK_ROOT/ndk/26.1.10909125}"
JAVA_HOME="${JAVA_HOME:-C:/Users/dongx/.jdks/liberica-17.0.21.0.3}"
GRADLE_HOME="${GRADLE_HOME:-$ROOT/out/tools/gradle-8.3}"
# Compile SDK pinned to 34: that is the newest platform the Android Gradle
# Plugin used by Qt 6.7 supports (minSdk stays 23 = Android 6.0).
TP_COMPILE_SDK="${TP_COMPILE_SDK:-34}"
TP_BUILD_TOOLS="${TP_BUILD_TOOLS:-34.0.0}"

export ANDROID_SDK_ROOT ANDROID_NDK_ROOT JAVA_HOME
export ANDROID_HOME="$ANDROID_SDK_ROOT"
if [ -d /mingw64/bin ]; then
    export PATH="/mingw64/bin:$PATH"   # cmake / ninja from MSYS2
fi
export PATH="$GRADLE_HOME/bin:$JAVA_HOME/bin:$PATH"

qt_android_dir() {
    case "$1" in
        arm64-v8a)   echo "$QT_BASE/$QT_VER/android_arm64_v8a" ;;
        armeabi-v7a) echo "$QT_BASE/$QT_VER/android_armv7" ;;
        *) echo "unsupported abi: $1" >&2; exit 1 ;;
    esac
}

VARIANT_WANTED=()
ABIS=()
for arg in "$@"; do
    case "$arg" in
        phone|tv) VARIANT_WANTED+=("$arg") ;;
        arm64-v8a|armeabi-v7a) ABIS+=("$arg") ;;
        *) echo "unknown argument: $arg" >&2; exit 1 ;;
    esac
done
[ ${#VARIANT_WANTED[@]} -eq 0 ] && VARIANT_WANTED=(phone tv)
[ ${#ABIS[@]} -eq 0 ] && ABIS=(arm64-v8a armeabi-v7a)

mkdir -p "$DIST"

# The Android Gradle wrapper downloads its own Gradle distribution, and
# services.gradle.org is frequently unreachable. Pre-seeding the cache with a
# local copy (GRADLE_DIST_ZIP=/path/to/gradle-8.3-bin.zip) makes the build
# offline-safe. The cache directory name is the wrapper's stable hash of the
# distributionUrl, so it can simply be hard-coded here.
if [ -n "${GRADLE_DIST_ZIP:-}" ] && [ -f "$GRADLE_DIST_ZIP" ]; then
    DIST_CACHE="${GRADLE_USER_HOME:-$HOME/.gradle}/wrapper/dists/gradle-8.3-bin/dxjbbhstwasg8cbags9q7cvli"
    mkdir -p "$DIST_CACHE"
    if [ ! -f "$DIST_CACHE/gradle-8.3-bin.zip" ]; then
        cp "$GRADLE_DIST_ZIP" "$DIST_CACHE/gradle-8.3-bin.zip"
    fi
fi

for variant in "${VARIANT_WANTED[@]}"; do
    for abi in "${ABIS[@]}"; do
        QT_ANDROID_DIR="$(qt_android_dir "$abi")"
        # Note: the Android build lives under out/ and not build/, because
        # build/ belongs to the desktop build script (which wipes it).
        BUILD="$ROOT/out/android/$variant-$abi"
        PKG="$BUILD/package"

        echo "=============================================================="
        echo "==> $variant / $abi"
        echo "=============================================================="

        # --- assemble the Qt package source directory -------------------
        # moc output belongs in the build directory; a stale source-tree .moc
        # (written by an older Qt when building the desktop app) would fail to
        # compile against this Qt version.
        find "$ROOT/src" -name '*.moc' -delete 2>/dev/null || true

        rm -rf "$PKG"
        mkdir -p "$PKG"
        cp -r "$ANDROID_DIR/package/common/." "$PKG/"
        cp "$ANDROID_DIR/package/$variant/AndroidManifest.xml" "$PKG/AndroidManifest.xml"
        mkdir -p "$PKG/libs"
        cp "$ANDROID_DIR"/libs/*.aar "$PKG/libs/" 2>/dev/null || true

        # --- configure --------------------------------------------------
        cmake -S "$ANDROID_DIR" -B "$BUILD" -G Ninja \
            -DCMAKE_TOOLCHAIN_FILE="$QT_ANDROID_DIR/lib/cmake/Qt6/qt.toolchain.cmake" \
            -DQT_HOST_PATH="$QT_HOST_PATH" \
            -DANDROID_ABI="$abi" \
            -DANDROID_PLATFORM="android-23" \
            -DANDROID_SDK_ROOT="$ANDROID_SDK_ROOT" \
            -DANDROID_NDK_ROOT="$ANDROID_NDK_ROOT" \
            -DCMAKE_BUILD_TYPE=Release \
            -DTP_VARIANT="$variant" \
            -DTP_PACKAGE_DIR="$PKG" \
            -DTP_APP_VARIANT="$variant"

        # --- build the shared library (not the default target: on Android the
        #     default target also runs androiddeployqt, which would pick an
        #     unsupported compile SDK - see below) -------------------------
        cmake --build "$BUILD" --target TerminalPP

        # --- package the APK --------------------------------------------
        # androiddeployqt is invoked directly (instead of the "apk" target):
        #   * it always writes the *newest* installed compile SDK into
        #     gradle.properties, and the Android Gradle Plugin shipped with
        #     Qt 6.7 (7.4.1) cannot read the API 35/36 resource table, so the
        #     value is pinned below,
        #   * it expects the application .so to already sit in
        #     android-build/libs/<abi>/ in this setup, which is prepared here.
        ANDROIDDEPLOYQT="$QT_HOST_PATH/bin/androiddeployqt.exe"
        SETTINGS="$BUILD/android-TerminalPP-deployment-settings.json"
        KEYSTORE="$ANDROID_DIR/keystore/terminalpp-debug.keystore"

        rm -rf "$BUILD/android-build"
        mkdir -p "$BUILD/android-build/libs/$abi"
        cp "$BUILD"/libTerminalPP_*.so "$BUILD/android-build/libs/$abi/"

        "$ANDROIDDEPLOYQT" --input "$SETTINGS" --output "$BUILD/android-build" \
            --apk --android-platform "android-$TP_COMPILE_SDK" || true

        PROPS="$BUILD/android-build/gradle.properties"
        if [ -f "$PROPS" ]; then
            sed -i -E \
                -e "s/^androidCompileSdkVersion=.*/androidCompileSdkVersion=android-$TP_COMPILE_SDK/" \
                -e "s/^androidBuildToolsVersion=.*/androidBuildToolsVersion=$TP_BUILD_TOOLS/" \
                "$PROPS"
        fi

        # androiddeployqt only builds the debug variant, so build the release
        # one explicitly; it comes out unsigned and is signed below.
        GRADLE_PROJECT="$BUILD/android-build"
        if [ -x "$GRADLE_PROJECT/gradlew" ]; then
            ( cd "$GRADLE_PROJECT" && ./gradlew assembleRelease -q ) || \
                echo "!! release gradle build failed, falling back to the debug apk" >&2
        fi
        APK="$GRADLE_PROJECT/build/outputs/apk/release/android-build-release-unsigned.apk"
        if [ ! -f "$APK" ]; then
            APK="$(find "$BUILD/android-build/build/outputs/apk" -name '*.apk' | head -n 1)"
        fi
        if [ ! -f "$APK" ]; then
            echo "!! APK not produced for $variant/$abi" >&2
            exit 1
        fi

        # androiddeployqt's release build is unsigned unless a keystore is
        # configured, and an unsigned APK cannot be installed. Sign (and align)
        # with the bundled debug keystore so the result is directly sideloadable.
        case "$APK" in
            *unsigned*)
                BUILD_TOOLS="$(ls -d "$ANDROID_SDK_ROOT"/build-tools/* 2>/dev/null | sort -V | tail -n 1)"
                KEYSTORE="$ANDROID_DIR/keystore/terminalpp-debug.keystore"
                ALIGNED="${APK%-unsigned.apk}-aligned.apk"
                SIGNED="${APK%-unsigned.apk}-signed.apk"
                if [ -f "$KEYSTORE" ] && [ -x "$BUILD_TOOLS/zipalign.exe" ]; then
                    "$BUILD_TOOLS/zipalign.exe" -f 4 "$APK" "$ALIGNED"
                    "$BUILD_TOOLS/apksigner.bat" sign \
                        --ks "$KEYSTORE" --ks-pass pass:terminalpp \
                        --key-pass pass:terminalpp --ks-key-alias terminalpp \
                        --out "$SIGNED" "$ALIGNED"
                    APK="$SIGNED"
                else
                    echo "!! no keystore / build-tools: shipping an UNSIGNED apk" >&2
                fi
                ;;
        esac

        OUT="$DIST/TerminalPP-$variant-$abi.apk"
        cp "$APK" "$OUT"
        echo "==> $OUT"
    done
done

echo "==> done: $DIST"
ls -l "$DIST"
