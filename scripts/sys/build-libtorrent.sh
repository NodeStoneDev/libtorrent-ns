#!/usr/bin/env bash
#
# Build a trim=0 shared libtorrent-ns from this checkout against caller-provided
# Boost headers and a static OpenSSL prefix.
#
# Environment:
#   SYS_WORK          build directory (required)
#   SYS_PREFIX        CMake install prefix (required)
#   BOOST_INCLUDE     directory containing boost/ (required)
#   OPENSSL_PREFIX    installed static OpenSSL prefix (required)
#   TOOLCHAIN_PREFIX  optional extra CMake prefix (MSYS2 MINGW_PREFIX, etc.)
#   SYS_CC / SYS_CXX  optional explicit compilers
#   SYS_CXX_FLAGS     optional extra CMAKE_CXX_FLAGS
#   SYS_OSX_ARCH      optional macOS cross-build architecture (for example arm64)

set -euo pipefail

die() { printf 'sys/build-libtorrent: %s\n' "$*" >&2; exit 1; }
note() { printf 'sys/build-libtorrent: %s\n' "$*" >&2; }

: "${SYS_WORK:?SYS_WORK is required}"
: "${SYS_PREFIX:?SYS_PREFIX is required}"
: "${BOOST_INCLUDE:?BOOST_INCLUDE is required}"
: "${OPENSSL_PREFIX:?OPENSSL_PREFIX is required}"

here="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

native_path() {
    if command -v cygpath >/dev/null 2>&1; then
        case "$1" in
            [A-Za-z]:*) printf '%s\n' "$1" ;;
            /*) cygpath -m "$1" ;;
            *) printf '%s\n' "$1" ;;
        esac
    else
        printf '%s\n' "$1"
    fi
}

SRC="$(native_path "$here")"
BUILD="$(native_path "$SYS_WORK")"
PREFIX="$(native_path "$SYS_PREFIX")"
BOOST_INC="$(native_path "$BOOST_INCLUDE")"
OPENSSL="$(native_path "$OPENSSL_PREFIX")"

mkdir -p "$BUILD" "$PREFIX"

JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)}"

cmake_args=(
    -S "$SRC"
    -B "$BUILD"
    -G Ninja
    -DCMAKE_BUILD_TYPE=MinSizeRel
    -DCMAKE_INSTALL_PREFIX="$PREFIX"
    -DCMAKE_INSTALL_LIBDIR=lib
    -DBUILD_SHARED_LIBS=ON
    -Dwebtorrent=OFF
    -Dbuild_tests=OFF
    -Dbuild_examples=OFF
    -Dbuild_tools=OFF
    -Dpython-bindings=OFF
    -DOPENSSL_ROOT_DIR="$OPENSSL"
    -DOPENSSL_USE_STATIC_LIBS=ON
    -DBOOST_ROOT="$(native_path "$(dirname "$BOOST_INCLUDE")")"
    -DBoost_NO_SYSTEM_PATHS=ON
    -DBOOST_INCLUDEDIR="$BOOST_INC"
    -DBoost_INCLUDE_DIR="$BOOST_INC"
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
)

if [[ -n "${TOOLCHAIN_PREFIX:-}" ]]; then
    cmake_args+=("-DCMAKE_PREFIX_PATH=$(native_path "$OPENSSL");$(native_path "$TOOLCHAIN_PREFIX")")
else
    cmake_args+=("-DCMAKE_PREFIX_PATH=$OPENSSL")
fi
if [[ -n "${SYS_CC:-}" ]]; then
    cmake_args+=("-DCMAKE_C_COMPILER=$SYS_CC")
fi
if [[ -n "${SYS_CXX:-}" ]]; then
    cmake_args+=("-DCMAKE_CXX_COMPILER=$SYS_CXX")
fi
if [[ -n "${SYS_CXX_FLAGS:-}" ]]; then
    cmake_args+=("-DCMAKE_CXX_FLAGS=$SYS_CXX_FLAGS")
fi
if [[ -n "${SYS_OSX_ARCH:-}" ]]; then
    cmake_args+=("-DCMAKE_OSX_ARCHITECTURES=$SYS_OSX_ARCH")
fi

note "configuring libtorrent-ns for $PREFIX"
cmake "${cmake_args[@]}"
note "building libtorrent-ns"
cmake --build "$BUILD" --parallel "$JOBS"
note "installing libtorrent-ns"
cmake --install "$BUILD"

[[ -f "$PREFIX/include/libtorrent/ns_version.hpp" ]] \
    || die "installed prefix is missing include/libtorrent/ns_version.hpp"

mkdir -p "$PREFIX/share/nodestone"
printf 'level=0\nmacros=\n' > "$PREFIX/share/nodestone/libtorrent-trim.txt"
cp "$here/COPYING" "$PREFIX/LICENSE"

note "done: $PREFIX"
