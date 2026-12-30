#!/usr/bin/env bash
#
# Copy the runtime DLLs required by the installed libtorrent DLL into
# <prefix>/bin. For MinGW/LLVM payloads these are the imported toolchain DLLs;
# for MSVC payloads this is the app-local Visual C++ CRT redistributable.
# Windows system DLLs stay OS-provided.

set -euo pipefail

die() { printf 'sys/collect-windows-runtime: %s\n' "$*" >&2; exit 1; }
note() { printf 'sys/collect-windows-runtime: %s\n' "$*" >&2; }

[[ $# -eq 2 || $# -eq 3 ]] || die "usage: $0 <install-prefix> <toolchain-bin> [msvc]"
PREFIX="$1"
TOOLCHAIN_BIN="$2"
MODE="${3:-mingw}"

if [[ "$MODE" == msvc ]]; then
    DLL=""
    for candidate in "$PREFIX/bin/libtorrent-rasterbar.dll" "$PREFIX/bin/torrent-rasterbar.dll"; do
        if [[ -f "$candidate" ]]; then
            DLL="$candidate"
            break
        fi
    done
    [[ -n "$DLL" ]] || die "missing libtorrent-rasterbar.dll or torrent-rasterbar.dll under $PREFIX/bin"

    redist_root=""
    if [[ -n "${VCToolsRedistDir:-}" ]]; then
        redist_root="$(cygpath -u "$VCToolsRedistDir" 2>/dev/null || printf '%s' "$VCToolsRedistDir")"
    else
        cl_path="$(command -v cl.exe || command -v cl || true)"
        [[ -n "$cl_path" ]] || die "cl.exe is not on PATH and VCToolsRedistDir is not set"
        cl_dir="$(dirname "$cl_path")"
        vc_root="$(cd "$cl_dir/../../../../../.." && pwd)"
        redist_root="$vc_root/Redist/MSVC"
    fi
    crt_dir="$(find "$redist_root" -maxdepth 4 -type d -path '*/x64/Microsoft.VC*.CRT' | sort | tail -1)"
    [[ -n "$crt_dir" && -d "$crt_dir" ]] || die "MSVC CRT redist directory not found under $redist_root"

    count=0
    for runtime in "$crt_dir"/*.dll; do
        [[ -f "$runtime" ]] || continue
        name="$(basename "$runtime")"
        cp -f "$runtime" "$PREFIX/bin/$name"
        chmod 755 "$PREFIX/bin/$name"
        note "bundled $name"
        count=$((count + 1))
    done
    [[ "$count" -gt 0 ]] || die "no MSVC CRT DLLs found in $crt_dir"
    note "done: $PREFIX/bin (MSVC)"
    exit 0
fi

DLL="$PREFIX/bin/libtorrent-rasterbar.dll"
if [[ -z "${OBJDUMP:-}" ]]; then
    if command -v objdump >/dev/null 2>&1; then
        OBJDUMP="objdump"
    elif command -v llvm-objdump >/dev/null 2>&1; then
        OBJDUMP="llvm-objdump"
    else
        die "neither objdump nor llvm-objdump is available"
    fi
fi
[[ -f "$DLL" ]] || die "missing $DLL"
[[ -d "$TOOLCHAIN_BIN" ]] || die "missing toolchain bin directory $TOOLCHAIN_BIN"

declare -a queue=("$DLL")
declare -A seen=()
while [[ ${#queue[@]} -gt 0 ]]; do
    current="${queue[0]}"
    queue=("${queue[@]:1}")
    while IFS= read -r name; do
        [[ -n "$name" ]] || continue
        if [[ -n "${seen[$name]:-}" ]]; then
            continue
        fi
        seen["$name"]=1
        if [[ -f "$TOOLCHAIN_BIN/$name" ]]; then
            dest="$PREFIX/bin/$name"
            cp -f "$TOOLCHAIN_BIN/$name" "$dest"
            chmod 755 "$dest"
            queue+=("$dest")
            note "bundled $name"
        fi
    done < <("$OBJDUMP" -p "$current" | awk '/^[[:space:]]*DLL Name:/ { print $3 }' | tr -d '\r')
done

note "done: $PREFIX/bin"
