#!/usr/bin/env bash
#
# Copy the MinGW/LLVM runtime DLLs imported by the installed libtorrent DLL into
# <prefix>/bin. Only DLLs found in the build toolchain are copied; Windows system
# DLLs stay OS-provided.

set -euo pipefail

die() { printf 'sys/collect-windows-runtime: %s\n' "$*" >&2; exit 1; }
note() { printf 'sys/collect-windows-runtime: %s\n' "$*" >&2; }

[[ $# -eq 2 ]] || die "usage: $0 <install-prefix> <toolchain-bin>"
PREFIX="$1"
TOOLCHAIN_BIN="$2"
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
