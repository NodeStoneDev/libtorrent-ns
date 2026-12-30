#!/usr/bin/env bash
#
# Build, verify, and package one platform payload inside a sys-release build job.
# The workflow supplies the matrix values as environment variables.

set -euo pipefail

die() { printf 'sys/ci-build-platform: %s\n' "$*" >&2; exit 1; }
note() { printf 'sys/ci-build-platform: %s\n' "$*" >&2; }

for required in RELEASE_VERSION PLATFORM_ID CRATE_NAME HOST_OS CXX_VALUE CXX_FLAGS_VALUE OPENSSL_TARGET_VALUE OPENSSL_CC_VALUE SCAN_FLAGS_VALUE GITHUB_SHA; do
    [[ -n "${!required+x}" ]] || die "$required is not set"
done

if [[ -n "${MSYS_BIN:-}" ]]; then
    if [[ -n "${CARGO_HOME:-}" ]]; then
        export PATH="${MSYS_BIN}:$(cygpath -u "${CARGO_HOME}")/bin:${PATH}"
    else
        export PATH="${MSYS_BIN}:${HOME}/.cargo/bin:${PATH}"
    fi
    TMP_ROOT="$(cygpath -u "${RUNNER_TEMP}")"
elif [[ "${HOST_OS}" == "windows" ]] && command -v cygpath >/dev/null 2>&1; then
    TMP_ROOT="$(cygpath -u "${RUNNER_TEMP}")"
else
    TMP_ROOT="${RUNNER_TEMP}"
fi
command -v python >/dev/null || die "python is not on PATH"
command -v cargo >/dev/null || die "cargo is not on PATH"
note "platform=${PLATFORM_ID} host=${HOST_OS} temp=${TMP_ROOT}"

# Git Bash on Windows puts /usr/bin ahead of the Visual Studio tools on PATH,
# so rustc resolves `link.exe` to Git's coreutils `link` and cargo package
# verification fails to link build scripts. Point the MSVC target linker and
# PATH at the real link.exe from the active Visual Studio environment.
if [[ "${HOST_OS}" == "windows" && "${CXX_VALUE}" == "cl" ]]; then
    [[ -n "${VCToolsInstallDir:-}" ]] || die "VCToolsInstallDir is not set"
    msvc_bin="$(cygpath -u "${VCToolsInstallDir}")bin/Hostx64/x64"
    [[ -x "${msvc_bin}/link.exe" ]] || die "MSVC link.exe not found at ${msvc_bin}"
    export PATH="${msvc_bin}:${PATH}"
    export CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_LINKER="$(cygpath -m "${msvc_bin}/link.exe")"
fi

# Native Windows Python (used by the MSVC job outside MSYS2) needs Windows
# paths; the MSYS2 jobs keep POSIX paths for their MSYS Python.
win_arg() {
    if [[ "${HOST_OS}" == "windows" && "${CXX_VALUE}" == "cl" ]] && command -v cygpath >/dev/null 2>&1; then
        cygpath -m "$1"
    else
        printf '%s\n' "$1"
    fi
}

OPENSSL_SRC="${TMP_ROOT}/openssl-src"
OPENSSL_BUILD="${TMP_ROOT}/openssl-build"
OPENSSL_PREFIX="${TMP_ROOT}/openssl-install"
LT_PREFIX="${TMP_ROOT}/lt-install"

bash scripts/sys/fetch-openssl.sh "${OPENSSL_SRC}"
export OPENSSL_TARGET="${OPENSSL_TARGET_VALUE}"
if [[ -n "${OPENSSL_CC_VALUE}" ]]; then
    export OPENSSL_CC="${OPENSSL_CC_VALUE}"
fi
bash scripts/sys/build-openssl-minimal.sh "${OPENSSL_TARGET}" "${OPENSSL_SRC}" "${OPENSSL_BUILD}" "${OPENSSL_PREFIX}"

export BOOST_INCLUDE="${PWD}/dist/boost"
export OPENSSL_PREFIX
export SYS_WORK="${TMP_ROOT}/lt-build"
export SYS_PREFIX="${LT_PREFIX}"
export SYS_CC="${CC_VALUE:-}"
export SYS_CXX="${CXX_VALUE}"
export SYS_CXX_FLAGS="${CXX_FLAGS_VALUE}"
export SYS_OSX_ARCH="${OSX_ARCH_VALUE:-}"
export TOOLCHAIN_PREFIX="${TOOLCHAIN_PREFIX_VALUE:-}"
bash scripts/sys/build-libtorrent.sh

case "${HOST_OS}" in
    linux)
        lib="$(find "${LT_PREFIX}/lib" -maxdepth 1 -type f -name 'libtorrent-rasterbar.so*' | head -1)"
        [[ -n "${lib}" ]] || die "built libtorrent shared library was not installed"
        patchelf --set-soname libtorrent-rasterbar.so "${lib}"
        ;;
    macos)
        lib="$(find "${LT_PREFIX}/lib" -maxdepth 1 -type f -name 'libtorrent-rasterbar*.dylib' | head -1)"
        [[ -n "${lib}" ]] || die "built libtorrent dylib was not installed"
        install_name_tool -id @rpath/libtorrent-rasterbar.dylib "${lib}"
        ;;
    windows)
        case "${CXX_VALUE}" in
            cl|cl.exe)
                bash scripts/sys/collect-windows-runtime.sh "${LT_PREFIX}" "" msvc
                ;;
            *)
                bash scripts/sys/collect-windows-runtime.sh "${LT_PREFIX}" "${MSYS_BIN}"
                ;;
        esac
        ;;
    *)
        die "unsupported HOST_OS=${HOST_OS}"
        ;;
esac

python scripts/sys/collect-boost-headers.py \
    --boost-include "$(win_arg "${BOOST_INCLUDE}")" \
    --lt-include "$(win_arg "${LT_PREFIX}/include")" \
    --openssl-include "$(win_arg "${OPENSSL_PREFIX}/include")" \
    --cxx "${CXX_VALUE}" \
    --cxxflags "${SCAN_FLAGS_VALUE}" \
    --out "$(win_arg "${TMP_ROOT}/boost-closure")"

python scripts/sys/pack-prefix.py \
    --prefix "$(win_arg "${LT_PREFIX}")" \
    --boost-include "$(win_arg "${TMP_ROOT}/boost-closure")" \
    --openssl-include "$(win_arg "${OPENSSL_PREFIX}/include")" \
    --boost-license "$(win_arg "dist/boost/LICENSE_1_0.txt")" \
    --openssl-license "$(win_arg "${OPENSSL_SRC}/LICENSE.txt")" \
    --target "${PLATFORM_ID}" \
    --release "${RELEASE_VERSION}" \
    --commit "${GITHUB_SHA}" \
    --openssl-linkage static \
    --out "crates/platforms/${PLATFORM_ID}"

CXX="${CXX_VALUE}" SMOKE_ARCH="${CROSS_ARCH_VALUE:-}" bash scripts/sys/smoke-native.sh "crates/platforms/${PLATFORM_ID}/native"
cargo package --manifest-path crates/Cargo.toml -p "${CRATE_NAME}" --allow-dirty
note "packaged ${CRATE_NAME} ${RELEASE_VERSION}"
