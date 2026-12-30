#!/usr/bin/env bash
#
# Build the minimal static OpenSSL embedded in a libtorrent-ns shared library.
#
# Usage:
#   scripts/sys/build-openssl-minimal.sh <openssl-target> <source-dir> <build-dir> <install-prefix>
#
# Platform examples:
#   linux-x86_64       linux-aarch64
#   darwin64-x86_64-cc darwin64-arm64-cc
#   mingw64            mingwarm64 (set OPENSSL_CC=clang in CLANGARM64)
#
# Only libraries and headers are installed. The resulting prefix is consumed
# by scripts/sys/pack-prefix.py, which ships the OpenSSL headers next to the
# statically linked libtorrent-ns library.

set -euo pipefail

die() { printf 'sys/build-openssl-minimal: %s\n' "$*" >&2; exit 1; }
note() { printf 'sys/build-openssl-minimal: %s\n' "$*" >&2; }

[[ $# -eq 4 ]] || die "usage: $0 <openssl-target> <source-dir> <build-dir> <install-prefix>"

OPENSSL_TARGET="$1"
SOURCE_DIR="$2"
BUILD_DIR="$3"
INSTALL_PREFIX="$4"

native_path() {
    if command -v cygpath >/dev/null 2>&1; then
        case "$1" in
            [A-Za-z]:*|/*) cygpath -m "$1" ;;
            *) printf '%s\n' "$1" ;;
        esac
    else
        printf '%s\n' "$1"
    fi
}

SRC="$(native_path "$SOURCE_DIR")"
BUILD="$(native_path "$BUILD_DIR")"
PREFIX="$(native_path "$INSTALL_PREFIX")"

[[ -f "$SRC/Configure" ]] || die "OpenSSL Configure not found under $SRC"

PERL="${PERL:-perl}"
JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)}"

is_msvc=0
case "$OPENSSL_TARGET" in
    VC-WIN*) is_msvc=1 ;;
esac
if [[ "$is_msvc" == 1 ]]; then
    MAKE="${MAKE:-nmake}"
else
    MAKE="${MAKE:-make}"
fi

command -v "$PERL" >/dev/null 2>&1 || die "Perl interpreter not found: $PERL"
command -v "$MAKE" >/dev/null 2>&1 || die "make not found: $MAKE"

mkdir -p "$BUILD"
cd "$BUILD"

CFLAGS_VALUE=""
if [[ "$is_msvc" == 0 ]]; then
    case "$OPENSSL_TARGET" in
        mingw*)
            CFLAGS_VALUE="-Os -ffunction-sections -fdata-sections -fno-ident"
            ;;
        *)
            CFLAGS_VALUE="-Os -fPIC -ffunction-sections -fdata-sections -fno-ident"
            ;;
    esac
    export CFLAGS="$CFLAGS_VALUE"
else
    unset CFLAGS
fi

note "configuring OpenSSL ($OPENSSL_TARGET) with prefix $PREFIX"
configure_args=(
    "$OPENSSL_TARGET"
    no-shared no-apps no-tests no-docs no-demos no-module no-legacy
    no-engine no-dso no-comp no-cmp no-cms no-ct no-ocsp no-srp no-psk no-ts
    no-http no-quic no-dtls no-ssl3 no-tls1 no-tls1_1 no-ssl-trace no-trace
    no-nextprotoneg no-sctp no-tfo no-afalgeng no-capieng no-padlockeng
    no-devcryptoeng no-idea no-rc2 no-rc4 no-rc5 no-bf no-cast no-seed
    no-md2 no-md4 no-mdc2 no-rmd160 no-whirlpool no-des no-sm2 no-sm3 no-sm4
    no-aria no-camellia no-ocb no-siv no-ec2m no-argon2 no-scrypt no-rfc3779
    no-filenames no-autoerrinit
    "--prefix=$PREFIX" --libdir=lib "--openssldir=$PREFIX/ssl"
)
if [[ -n "${OPENSSL_CC:-}" ]]; then
    configure_args+=("CC=$OPENSSL_CC")
fi
"$PERL" "$SRC/Configure" "${configure_args[@]}"

note "building OpenSSL libraries"
if [[ "$is_msvc" == 1 ]]; then
    "$MAKE" build_libs PERL="$PERL"
else
    "$MAKE" -j"$JOBS" build_libs PERL="$PERL"
fi

note "installing OpenSSL headers and static archives"
"$MAKE" install_dev PERL="$PERL"

if [[ "$is_msvc" == 1 ]]; then
    [[ -f "$PREFIX/lib/libssl.lib" && -f "$PREFIX/lib/libcrypto.lib" ]] \
        || die "static OpenSSL libraries were not installed under $PREFIX/lib"
    note "done: $PREFIX/lib/libssl.lib and libcrypto.lib"
else
    [[ -f "$PREFIX/lib/libssl.a" && -f "$PREFIX/lib/libcrypto.a" ]] \
        || die "static OpenSSL archives were not installed under $PREFIX/lib"
    note "done: $PREFIX/lib/libssl.a and libcrypto.a"
fi
