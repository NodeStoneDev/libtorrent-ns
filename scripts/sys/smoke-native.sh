#!/usr/bin/env bash
#
# Compile and run a small C++ program against a packed platform payload. This
# checks the packaged headers, link library, runtime loader path and NS identity
# together before the crate is packaged.
#
# For a cross-compiled macOS payload set SMOKE_ARCH (for example arm64): the
# smoke binary is compiled and linked for that architecture, and its Mach-O
# architecture and dylib reference are verified without executing it.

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

case "$(basename "${CXX:-c++}" | tr '[:upper:]' '[:lower:]')" in
    cl|cl.exe)
        # Native MSVC payload: cl.exe needs Windows-style paths and accepts
        # dash-prefixed options. Pass backslash paths and disable MSYS argument
        # conversion, otherwise Git Bash rewrites `C:/...` inside -Fo/-Fe into
        # a POSIX-looking path before cl sees it. Runtime DLLs (libtorrent +
        # MSVC CRT) are discovered through the packaged bin directory on PATH.
        if command -v cygpath >/dev/null 2>&1; then
            WIN_NATIVE="$(cygpath -w "$NATIVE")"
            WIN_TMP="$(cygpath -w "$TMP")"
        else
            WIN_NATIVE="$NATIVE"
            WIN_TMP="$TMP"
        fi
        MSYS2_ARG_CONV_EXCL='*' "$CXX" -nologo -std:c++17 -EHsc -W4 -WX \
            -I "$WIN_NATIVE\\include" "$WIN_TMP\\smoke.cpp" \
            -Fo"$WIN_TMP\\smoke.obj" -Fe"$WIN_TMP\\smoke.exe" \
            -link -LIBPATH:"$WIN_NATIVE\\lib" torrent-rasterbar.lib
        export PATH="$NATIVE/bin:$PATH"
        "$TMP/smoke.exe"
        exit 0
        ;;
esac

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
        # Cross-compiled payloads are link-checked here and runtime-tested on
        # the matching architecture separately.
        if [[ -n "${SMOKE_ARCH:-}" ]]; then
            "$CXX" -std=c++17 -Wall -Wextra -Werror -arch "$SMOKE_ARCH" \
                -I "$NATIVE/include" "$TMP/smoke.cpp" \
                -L "$NATIVE/lib" -ltorrent-rasterbar \
                -Wl,-rpath,"$NATIVE/lib" -o "$TMP/smoke"
        else
            "$CXX" -std=c++17 -Wall -Wextra -Werror \
                -I "$NATIVE/include" "$TMP/smoke.cpp" \
                -L "$NATIVE/lib" -ltorrent-rasterbar \
                -Wl,-rpath,"$NATIVE/lib" -o "$TMP/smoke"
        fi
        # Do not rely only on the absolute rpath: verify the packaged install
        # name resolves like a consumer that embeds the dylib in its bundle.
        if [[ -n "${SMOKE_ARCH:-}" ]]; then
            lipo -archs "$TMP/smoke" | grep -qx "$SMOKE_ARCH"
            lipo -archs "$NATIVE/lib/libtorrent-rasterbar.dylib" | grep -qx "$SMOKE_ARCH"
            otool -arch "$SMOKE_ARCH" -L "$TMP/smoke" | grep -F 'libtorrent-rasterbar.dylib'
            note "cross-compiled arm64 smoke binary linked; runtime check skipped on $(uname -m)"
        else
            otool -L "$TMP/smoke" | grep -F 'libtorrent-rasterbar.dylib'
            "$TMP/smoke"
        fi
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
