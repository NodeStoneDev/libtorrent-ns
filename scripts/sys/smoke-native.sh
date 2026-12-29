#!/usr/bin/env bash
#
# Compile and run a small C++ program against a packed platform payload. This
# checks the packaged headers, link library, runtime loader path and NS identity
# together before the crate is packaged.

set -euo pipefail

die() { printf 'sys/smoke-native: %s\n' "$*" >&2; exit 1; }
note() { printf 'sys/smoke-native: %s\n' "$*" >&2; }

[[ $# -eq 1 ]] || die "usage: $0 <native-root>"
NATIVE="$(cd "$1" && pwd)"
CXX="${CXX:-c++}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/smoke.cpp" <<'CPP'
#include <cstring>
#include <iostream>

#include <libtorrent/version.hpp>
#include <libtorrent/ns_version.hpp>

int main()
{
    std::cout << "libtorrent=" << libtorrent::version()
              << " ns=" << libtorrent::ns_version()
              << " ns_abi=" << libtorrent::ns_abi_version() << '\n';
    if (std::strcmp(libtorrent::ns_version(), LIBTORRENT_NS_VERSION) != 0)
        return 2;
    if (libtorrent::ns_abi_version() != LIBTORRENT_NS_ABI)
        return 3;
    return 0;
}
CPP

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        CXX="${CXX:-g++}"
        "$CXX" -std=c++17 -Wall -Wextra -Werror \
            -I "$NATIVE/include" "$TMP/smoke.cpp" \
            -L "$NATIVE/lib" -ltorrent-rasterbar \
            -o "$TMP/smoke.exe"
        export PATH="$NATIVE/bin:$PATH"
        "$TMP/smoke.exe"
        ;;
    Darwin)
        "$CXX" -std=c++17 -Wall -Wextra -Werror \
            -I "$NATIVE/include" "$TMP/smoke.cpp" \
            -L "$NATIVE/lib" -ltorrent-rasterbar \
            -Wl,-rpath,"$NATIVE/lib" \
            -o "$TMP/smoke"
        # Do not rely only on the absolute rpath: verify the packaged install
        # name resolves like a consumer that embeds the dylib in its bundle.
        otool -L "$TMP/smoke" | grep -F 'libtorrent-rasterbar.dylib'
        "$TMP/smoke"
        ;;
    Linux)
        "$CXX" -std=c++17 -Wall -Wextra -Werror \
            -I "$NATIVE/include" "$TMP/smoke.cpp" \
            -L "$NATIVE/lib" -ltorrent-rasterbar \
            -Wl,-rpath,"\$ORIGIN" \
            -o "$TMP/smoke"
        if command -v readelf >/dev/null 2>&1; then
            readelf -d "$TMP/smoke" | grep -F 'libtorrent-rasterbar.so' \
                || die "smoke binary has no libtorrent-rasterbar dependency"
            readelf -d "$NATIVE/lib/libtorrent-rasterbar.so" | grep -F 'SONAME' \
                || die "packaged libtorrent has no SONAME"
        fi
        # Put the smoke binary beside a copy of the library so $ORIGIN resolves
        # without LD_LIBRARY_PATH, exercising the packaged runtime setup.
        cp "$NATIVE/lib/libtorrent-rasterbar.so" "$TMP/"
        "$TMP/smoke"
        ;;
    *)
        die "unsupported host $(uname -s)"
        ;;
esac

note "passed against $NATIVE"
