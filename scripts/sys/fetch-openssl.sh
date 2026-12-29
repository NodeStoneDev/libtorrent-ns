#!/usr/bin/env bash
#
# Fetch the pinned OpenSSL source tree used by the Windows x64 release build.
#
# The release builds libtorrent against a small static OpenSSL instead of the
# full MSYS2 package. Keeping the version and checksum here makes that build
# input auditable and independent of the runner's package mirror.
#
# Usage:
#   scripts/fetch-openssl.sh <destination-dir>
#
# The source is extracted directly into <destination-dir> (the release tarball's
# single top-level directory is stripped). Set OPENSSL_TARBALL to a local copy of
# the release tarball to avoid the download while still verifying its checksum.
# GITHUB_ENV, when set, receives NODESTONE_OPENSSL_VERSION and
# NODESTONE_OPENSSL_SOURCE_SHA256.

set -euo pipefail

die() { printf 'fetch-openssl: %s\n' "$*" >&2; exit 1; }
note() { printf 'fetch-openssl: %s\n' "$*" >&2; }

[[ $# -eq 1 ]] || die "usage: $0 <destination-dir>"
DEST="$1"

# MSYS2 callers commonly pass Windows paths (D:\a\_temp\...). Convert them to
# POSIX form so mkdir and tar do not mistake the drive letter for a remote host.
if command -v cygpath >/dev/null 2>&1; then
    case "$DEST" in
        [A-Za-z]:*) DEST="$(cygpath -u "$DEST")" ;;
    esac
fi

OPENSSL_VERSION="3.6.2"
OPENSSL_SHA256="aaf51a1fe064384f811daeaeb4ec4dce7340ec8bd893027eee676af31e83a04f"
OPENSSL_URL="https://github.com/openssl/openssl/releases/download/openssl-${OPENSSL_VERSION}/openssl-${OPENSSL_VERSION}.tar.gz"

tar_sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        die "neither sha256sum nor shasum is available"
    fi
}

rm -rf "$DEST"
mkdir -p "$(dirname "$DEST")"

tarball=""
downloaded=0
cleanup() {
    if [[ "$downloaded" = 1 && -f "$tarball" ]]; then
        rm -f "$tarball"
    fi
}
trap cleanup EXIT

if [[ -n "${OPENSSL_TARBALL:-}" ]]; then
    tarball="$OPENSSL_TARBALL"
    if command -v cygpath >/dev/null 2>&1; then
        case "$tarball" in
            [A-Za-z]:*) tarball="$(cygpath -u "$tarball")" ;;
        esac
    fi
    [[ -f "$tarball" ]] || die "OPENSSL_TARBALL is not a file: $tarball"
    note "using local tarball $tarball"
else
    tarball="$(mktemp "${TMPDIR:-/tmp}/openssl-${OPENSSL_VERSION}.XXXXXX.tar.gz")"
    downloaded=1
    note "downloading $OPENSSL_URL"
    curl -fL --retry 3 --retry-delay 2 -o "$tarball" "$OPENSSL_URL" \
        || die "cannot download $OPENSSL_URL"
fi

actual="$(tar_sha256 "$tarball")"
[[ "$actual" = "$OPENSSL_SHA256" ]] \
    || die "OpenSSL tarball SHA-256 mismatch: got $actual, expected $OPENSSL_SHA256"

mkdir -p "$DEST"
tar -xzf "$tarball" --strip-components=1 -C "$DEST" \
    || die "cannot extract $tarball"
[[ -f "$DEST/Configure" && -f "$DEST/LICENSE.txt" ]] \
    || die "extracted tree is missing Configure or LICENSE.txt"

if [[ -n "${GITHUB_ENV:-}" ]]; then
    {
        printf 'NODESTONE_OPENSSL_VERSION=%s\n' "$OPENSSL_VERSION"
        printf 'NODESTONE_OPENSSL_SOURCE_SHA256=%s\n' "$OPENSSL_SHA256"
    } >> "$GITHUB_ENV"
fi

printf 'openssl_version=%s\n' "$OPENSSL_VERSION"
printf 'openssl_source_sha256=%s\n' "$OPENSSL_SHA256"
