#!/usr/bin/env bash
#
# Download and extract the pinned Boost headers used by the sys release jobs.
# Only headers and the Boost license are installed; no compiled Boost libraries
# are needed by libtorrent-ns.

set -euo pipefail

die() { printf 'sys/prepare-boost: %s\n' "$*" >&2; exit 1; }
note() { printf 'sys/prepare-boost: %s\n' "$*" >&2; }

[[ $# -ge 1 && $# -le 2 ]] || die "usage: $0 <destination-dir> [cache-dir]"
DEST="$1"
CACHE="${2:-$PWD/.cache/boost}"
BOOST_VERSION="1.92.0"
BOOST_TAG="boost-1_92_0"
BOOST_ARCHIVE="boost-1.92.0-b2-nodocs.tar.gz"
BOOST_URL="https://github.com/boostorg/boost/releases/download/boost-${BOOST_VERSION}/${BOOST_ARCHIVE}"
BOOST_SHA256="e2a814b3a158ab482c7a3d330f8bf5a7a8423d258a4e2fb396996e00fcee2111"

mkdir -p "$CACHE" "$DEST"
TARBALL="$CACHE/$BOOST_ARCHIVE"

if [[ ! -f "$TARBALL" ]]; then
    note "downloading Boost $BOOST_VERSION"
    curl -fL --retry 4 --retry-delay 2 -o "$TARBALL.part" "$BOOST_URL"
    mv "$TARBALL.part" "$TARBALL"
fi

if command -v sha256sum >/dev/null 2>&1; then
    echo "$BOOST_SHA256  $TARBALL" | sha256sum -c -
else
    echo "$BOOST_SHA256  $TARBALL" | shasum -a 256 -c -
fi

rm -rf "$DEST/boost" "$DEST/LICENSE_1_0.txt"
note "extracting Boost headers"
tar -xzf "$TARBALL" -C "$DEST" --strip-components=1 \
    "boost-${BOOST_VERSION}/boost" "boost-${BOOST_VERSION}/LICENSE_1_0.txt"

[[ -f "$DEST/boost/version.hpp" && -f "$DEST/LICENSE_1_0.txt" ]] \
    || die "Boost extraction did not produce the expected headers and license"

note "done: $DEST/boost"
