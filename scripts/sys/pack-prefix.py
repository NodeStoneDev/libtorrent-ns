#!/usr/bin/env python3
"""Turn a libtorrent-ns install prefix into a platform crate payload.

The resulting native/ directory is self-contained: libtorrent-ns headers,
Boost and OpenSSL headers, the shared library, Windows runtime DLLs, licenses,
build metadata and a deterministic SHA-256 manifest.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import stat
import sys
from pathlib import Path

TARGETS = {
    "linux-x64": "x86_64-unknown-linux-gnu",
    "linux-arm64": "aarch64-unknown-linux-gnu",
    "windows-x64": "x86_64-pc-windows-gnu",
    "windows-x64-msvc": "x86_64-pc-windows-msvc",
    "windows-arm64": "aarch64-pc-windows-gnullvm",
    "macos-x64": "x86_64-apple-darwin",
    "macos-arm64": "aarch64-apple-darwin",
}


def die(message: str) -> None:
    print(f"pack-prefix: {message}", file=sys.stderr)
    raise SystemExit(1)


def read(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        die(f"cannot read {path}: {exc}")


def parse_string_define(text: str, name: str) -> str | None:
    for line in text.splitlines():
        match = re.match(rf"^\s*#\s*define\s+{re.escape(name)}\s+(.+?)\s*$", line)
        if not match:
            continue
        value = match.group(1)
        if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
            value = value[1:-1]
        return value
    return None


def parse_int_define(text: str, name: str) -> int | None:
    value = parse_string_define(text, name)
    if value is None:
        return None
    match = re.match(r"^(\d+)", value)
    return int(match.group(1)) if match else None


def parse_key_values(path: Path) -> dict[str, str]:
    text = read(path)
    result: dict[str, str] = {}
    for index, line in enumerate(text.splitlines(), start=1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            die(f"{path}:{index}: expected key=value")
        key, value = line.split("=", 1)
        result[key.strip()] = value.strip()
    return result


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def copy_tree(source: Path, destination: Path) -> None:
    if not source.is_dir():
        die(f"missing directory: {source}")
    shutil.copytree(source, destination, copy_function=shutil.copy2)


def copy_file(source: Path, destination: Path) -> None:
    if not source.is_file():
        die(f"missing file: {source}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, destination)


def boost_version(include_root: Path) -> str:
    header = read(include_root / "boost/version.hpp")
    value = parse_int_define(header, "BOOST_VERSION")
    if value is None:
        die("cannot determine Boost version from boost/version.hpp")
    return f"{value // 100000}.{(value // 100) % 1000}.{value % 100}"


def openssl_version(include_root: Path) -> str:
    header = read(include_root / "openssl/opensslv.h")
    value = parse_string_define(header, "OPENSSL_VERSION_STR")
    if value is None:
        value = parse_string_define(header, "OPENSSL_VERSION_TEXT")
    if value is None:
        die("cannot determine OpenSSL version from openssl/opensslv.h")
    match = re.search(r"(\d+\.\d+\.\d+[A-Za-z0-9.-]*)", value)
    return match.group(1) if match else value


def collect_relative_files(root: Path) -> list[Path]:
    files: list[Path] = []
    for directory, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for filename in sorted(filenames):
            path = Path(directory) / filename
            if path.is_symlink():
                die(f"symlinks are not allowed in payloads: {path}")
            if path.is_file():
                files.append(path.relative_to(root))
    return sorted(files)


def stage_libraries(source_prefix: Path, native: Path, target: str) -> tuple[list[str], list[str]]:
    lib_dir = next(
        (source_prefix / name for name in ("lib", "lib64") if (source_prefix / name).is_dir()),
        None,
    )
    if lib_dir is None:
        die(f"{source_prefix} has no lib/ or lib64/ directory")
    native_lib = native / "lib"
    native_bin = native / "bin"
    native_lib.mkdir(parents=True, exist_ok=True)
    native_bin.mkdir(parents=True, exist_ok=True)

    if target.startswith("windows-"):
        candidates = [
            name
            for name in (
                "libtorrent-rasterbar.dll.a",
                "libtorrent-rasterbar.a",
                "libtorrent-rasterbar.lib",
                "torrent-rasterbar.lib",
            )
            if (lib_dir / name).is_file()
        ]
        if not candidates:
            die(f"{lib_dir} has no libtorrent-rasterbar import library")
        link_name = candidates[0]
        copy_file(lib_dir / link_name, native_lib / link_name)
        source_bin = source_prefix / "bin"
        dlls = sorted(path.name for path in source_bin.glob("*.dll")) if source_bin.is_dir() else []
        if not any(name in dlls for name in ("libtorrent-rasterbar.dll", "torrent-rasterbar.dll")):
            die(f"{source_bin} does not contain a libtorrent-rasterbar DLL")
        for name in dlls:
            copy_file(source_bin / name, native_bin / name)
        return [link_name], dlls

    if target.startswith("macos-"):
        candidate = lib_dir / "libtorrent-rasterbar.dylib"
        if not candidate.exists():
            candidates = sorted(lib_dir.glob("libtorrent-rasterbar*.dylib"))
            if not candidates:
                die(f"{lib_dir} has no libtorrent-rasterbar dylib")
            candidate = candidates[0]
        # Dereference the install-name symlinks and ship one canonical file.
        copy_file(candidate.resolve(), native_lib / "libtorrent-rasterbar.dylib")
        return ["libtorrent-rasterbar.dylib"], ["libtorrent-rasterbar.dylib"]

    candidate = lib_dir / "libtorrent-rasterbar.so"
    if not candidate.exists():
        candidates = sorted(lib_dir.glob("libtorrent-rasterbar.so.*"))
        if not candidates:
            die(f"{lib_dir} has no libtorrent-rasterbar shared library")
        candidate = candidates[0]
    copy_file(candidate.resolve(), native_lib / "libtorrent-rasterbar.so")
    return ["libtorrent-rasterbar.so"], ["libtorrent-rasterbar.so"]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--prefix", required=True, type=Path)
    parser.add_argument("--boost-include", required=True, type=Path)
    parser.add_argument("--openssl-include", required=True, type=Path)
    parser.add_argument("--boost-license", required=True, type=Path)
    parser.add_argument("--openssl-license", required=True, type=Path)
    parser.add_argument("--target", required=True, choices=sorted(TARGETS))
    parser.add_argument("--release", required=True)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--openssl-linkage", default="static", choices=["static", "shared"])
    args = parser.parse_args()

    if not re.fullmatch(r"[0-9a-f]{40}", args.commit):
        die("--commit must be a full lowercase 40-character git SHA")
    if not re.fullmatch(r"\d+\.\d+\.\d+-ns\.\d+", args.release):
        die("--release must look like 2.1.3-ns.1")

    source_prefix = args.prefix.resolve()
    crate_dir = args.out.resolve()
    manifest_path = crate_dir / "Cargo.toml"
    if not manifest_path.is_file():
        die(f"{crate_dir} is not a platform crate directory (Cargo.toml missing)")
    if f'name = "libtorrent-ns-sys-{args.target}"' not in read(manifest_path):
        die(f"{crate_dir} is not the template for {args.target}")

    lt_include = source_prefix / "include"
    ns_header = read(lt_include / "libtorrent/ns_version.hpp") if (lt_include / "libtorrent/ns_version.hpp").is_file() else ""
    release = parse_string_define(ns_header, "LIBTORRENT_NS_VERSION")
    ns_abi = parse_int_define(ns_header, "LIBTORRENT_NS_ABI")
    if release is None or ns_abi is None:
        die("source prefix is not a libtorrent-ns install (ns_version.hpp missing or invalid)")
    if release != args.release:
        die(f"source prefix reports libtorrent-ns {release}, expected {args.release}")
    version_header = read(lt_include / "libtorrent/version.hpp")
    upstream_version = parse_string_define(version_header, "LIBTORRENT_VERSION")
    if upstream_version is None:
        die("cannot determine upstream libtorrent version")
    upstream_version = upstream_version[:-2] if upstream_version.endswith(".0") else upstream_version

    stamp_path = source_prefix / "share/nodestone/libtorrent-trim.txt"
    stamp = parse_key_values(stamp_path)
    if stamp.get("level") != "0":
        die(f"{stamp_path} does not declare trim level 0")

    boost_root = args.boost_include.resolve()
    openssl_root = args.openssl_include.resolve()
    if not (boost_root / "boost/version.hpp").is_file():
        die(f"{boost_root} does not contain boost/version.hpp")
    if not (openssl_root / "openssl/ssl.h").is_file():
        die(f"{openssl_root} does not contain openssl/ssl.h")
    boost_ver = boost_version(boost_root)
    openssl_ver = openssl_version(openssl_root)

    native = crate_dir / "native"
    if native.exists():
        shutil.rmtree(native)
    native.mkdir(parents=True)

    copy_tree(lt_include / "libtorrent", native / "include/libtorrent")
    copy_tree(boost_root / "boost", native / "include/boost")
    copy_tree(openssl_root / "openssl", native / "include/openssl")
    link_files, runtime_files = stage_libraries(source_prefix, native, args.target)
    copy_file(args.boost_license.resolve(), native / "share/licenses/Boost.txt")
    copy_file(args.openssl_license.resolve(), native / "share/licenses/OpenSSL.txt")
    (native / "share/nodestone").mkdir(parents=True, exist_ok=True)
    shutil.copy2(stamp_path, native / "share/nodestone/libtorrent-trim.txt")
    copy_file(source_prefix / "LICENSE", native / "share/licenses/libtorrent-ns.txt")

    build_info = "\n".join(
        [
            f"release={args.release}",
            f"target={TARGETS[args.target]}",
            f"upstream_version={upstream_version}",
            f"ns_abi={ns_abi}",
            "trim_level=0",
            f"commit={args.commit}",
            f"link_files={','.join(link_files)}",
            f"runtime_files={','.join(runtime_files)}",
            "",
        ]
    )
    info_path = native / "share/libtorrent-ns/build-info.txt"
    info_path.parent.mkdir(parents=True, exist_ok=True)
    info_path.write_text(build_info, encoding="utf-8", newline="\n")

    files = []
    for relative in collect_relative_files(native):
        path = native / relative
        files.append(
            {
                "path": relative.as_posix(),
                "bytes": path.stat().st_size,
                "sha256": sha256(path),
            }
        )

    manifest = {
        "schema": "libtorrent-ns-sys-manifest/1",
        "release": args.release,
        "package": f"libtorrent-ns-sys-{args.target}",
        "target": args.target,
        "target_triple": TARGETS[args.target],
        "upstream_version": upstream_version,
        "ns_abi": ns_abi,
        "trim_level": 0,
        "commit": args.commit,
        "boost": {"version": boost_ver, "license": "BSL-1.0"},
        "openssl": {"version": openssl_ver, "linkage": args.openssl_linkage, "license": "Apache-2.0"},
        "libtorrent_ns": {"license": "BSD-3-Clause"},
        "link_files": link_files,
        "runtime_files": runtime_files,
        "files": files,
    }
    manifest_path = native / "share/libtorrent-ns/manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")

    # Make shared objects executable regardless of the umask of the staging host.
    for name in runtime_files:
        if name.endswith((".so", ".so.2.1", ".so.2.1.3", ".dylib")):
            target = native / ("bin" if name.endswith(".dll") else "lib") / name
            if target.exists():
                target.chmod(target.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    total = sum(entry["bytes"] for entry in files) + manifest_path.stat().st_size
    print(
        f"packed libtorrent-ns-sys-{args.target} {args.release} ({args.target}): "
        f"{len(files)} files, {total / (1024 * 1024):.2f} MiB uncompressed"
    )
    print(f"manifest: {manifest_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
