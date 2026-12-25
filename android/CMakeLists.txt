cmake_minimum_required(VERSION 3.21)

# ---------------------------------------------------------------------------
# Terminal++ — Android build.
#
# This reuses *every* source file of the desktop application; the Android
# specific parts live in src/android/ and in Q_OS_ANDROID branches inside the
# regular sources. Run it through android/build-android.sh, which sets up the
# Qt/NDK paths and assembles the per-variant package directory.
# ---------------------------------------------------------------------------
project(TerminalPPAndroid VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

set(TP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(TP_SRC "${TP_ROOT}/src")
set(TP_ABI "${ANDROID_ABI}")
set(TP_DEPS "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/${TP_ABI}")

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network PrintSupport)
qt_standard_project_setup()

# --- application sources: exactly the desktop tree (no feature left behind) ---
file(GLOB_RECURSE TP_SOURCES CONFIGURE_DEPENDS "${TP_SRC}/*.cpp")
file(GLOB_RECURSE TP_HEADERS CONFIGURE_DEPENDS "${TP_SRC}/*.h")

qt_add_executable(TerminalPP
    ${TP_SOURCES}
    ${TP_HEADERS}
    "${TP_ROOT}/resources/resources.qrc"
)

target_include_directories(TerminalPP PRIVATE "${TP_SRC}")

target_link_libraries(TerminalPP PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Network
    Qt6::PrintSupport
    z
    log
)

# --- libssh2 (+ mbedTLS) : native SSH / SFTP ---------------------------------
set(TP_SSH2 "${TP_DEPS}/lib/libssh2.a")
if (EXISTS "${TP_SSH2}")
    target_include_directories(TerminalPP PRIVATE "${TP_DEPS}/include")
    target_link_libraries(TerminalPP PRIVATE
        "${TP_SSH2}"
        "${TP_DEPS}/lib/libmbedcrypto.a"
        "${TP_DEPS}/lib/libmbedtls.a"
        "${TP_DEPS}/lib/libmbedx509.a"
    )
    add_compile_definitions(TP_HAVE_LIBSSH2=1)
else()
    message(FATAL_ERROR "libssh2 not found in ${TP_DEPS} - run android/build-deps.sh first")
endif()

# --- libsmb2 : SMB2/3 shared folders (optional) ------------------------------
set(TP_LIBSMB2 "${TP_DEPS}/lib/libsmb2.a")
if (EXISTS "${TP_LIBSMB2}")
    target_link_libraries(TerminalPP PRIVATE "${TP_LIBSMB2}")
    add_compile_definitions(TP_HAVE_LIBSMB2=1)
endif()

# --- PDFium : packaged as an extra native library, loaded with dlopen() -----
set(TP_PDFIUM "${TP_DEPS}/lib/libpdfium.so")

# --- Android package metadata (override with -DTP_VARIANT=tv) ---------------
set(TP_VARIANT "phone" CACHE STRING "phone or tv")
set(TP_PACKAGE_DIR "${CMAKE_CURRENT_BINARY_DIR}/package" CACHE PATH "assembled package source dir")
set(TP_PACKAGE_NAME "org.terminalpp" CACHE STRING "Android application id")
set(TP_VERSION_NAME "1.0.0" CACHE STRING "versionName")
set(TP_VERSION_CODE "1" CACHE STRING "versionCode")
set(TP_MIN_SDK "23" CACHE STRING "minSdkVersion")
set(TP_TARGET_SDK "34" CACHE STRING "targetSdkVersion")

set_target_properties(TerminalPP PROPERTIES
    QT_ANDROID_PACKAGE_SOURCE_DIR "${TP_PACKAGE_DIR}"
    QT_ANDROID_PACKAGE_NAME "${TP_PACKAGE_NAME}"
    QT_ANDROID_APP_NAME "Terminal++"
    QT_ANDROID_VERSION_NAME "${TP_VERSION_NAME}"
    QT_ANDROID_VERSION_CODE "${TP_VERSION_CODE}"
    QT_ANDROID_MIN_SDK_VERSION "${TP_MIN_SDK}"
    QT_ANDROID_TARGET_SDK_VERSION "${TP_TARGET_SDK}"
)

if (EXISTS "${TP_PDFIUM}")
    set_target_properties(TerminalPP PROPERTIES
        QT_ANDROID_EXTRA_LIBS "${TP_PDFIUM}"
    )
else()
    message(WARNING "libpdfium.so missing: the PDF viewer will fall back to the "
                    "built-in rasteriser.")
endif()
