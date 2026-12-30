#!/usr/bin/env python3
"""Verify that a platform .crate carries a complete, hash-consistent native payload."""

from __future__ import annotations

import argparse
import hashlib
import json
import tarfile
from pathlib import PurePosixPath


def die(message: str) -> None:
    raise SystemExit(f"sys/verify-platform-crate: {message}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("crate", nargs="?", type=str)
    parser.add_argument("--name", required=True)
    parser.add_argument("--version", required=True)
    args = parser.parse_args()
    if not args.crate:
        die("usage: verify-platform-crate.py <crate-file> --name <crate> --version <release>")

    prefix = f"{args.name}-{args.version}/"
    files: dict[str, bytes] = {}
    shared_library_modes: dict[str, int] = {}
    try:
        with tarfile.open(args.crate, "r:gz") as archive:
            for member in archive.getmembers():
                path = PurePosixPath(member.name)
                if path.is_absolute() or ".." in path.parts:
                    die(f"unsafe path in {args.crate}: {member.name}")
                if not member.isfile():
                    continue
                if not member.name.startswith(prefix):
                    die(f"unexpected top-level path {member.name} in {args.crate}")
                relative = member.name[len(prefix) :]
                extracted = archive.extractfile(member)
                if extracted is None:
                    die(f"cannot read {member.name}")
                files[relative] = extracted.read()
                if relative.startswith("native/lib/") and (
                    relative.endswith(".dylib") or ".so" in PurePosixPath(relative).name
                ):
                    shared_library_modes[relative] = member.mode
    except (OSError, tarfile.TarError) as error:
        die(f"cannot read {args.crate}: {error}")

    for relative, mode in shared_library_modes.items():
        if not (mode & 0o100):
            die(f"{args.crate} native shared library {relative} is not executable (mode {mode:o})")

    manifest_bytes = files.get("native/share/libtorrent-ns/manifest.json")
    if manifest_bytes is None:
        die(f"{args.crate} has no native/share/libtorrent-ns/manifest.json")
    manifest = json.loads(manifest_bytes)
    if manifest.get("schema") != "libtorrent-ns-sys-manifest/1":
        die(f"{args.crate} has an unexpected manifest schema")
    if manifest.get("release") != args.version or manifest.get("package") != args.name:
        die(f"{args.crate} manifest release/package does not match {args.name} {args.version}")
    if manifest.get("trim_level") != 0:
        die(f"{args.crate} manifest is not trim level 0")
    entries = manifest.get("files")
    if not isinstance(entries, list) or not entries:
        die(f"{args.crate} manifest lists no payload files")
    listed: set[str] = set()
    for entry in entries:
        path = entry.get("path") if isinstance(entry, dict) else None
        if not isinstance(path, str) or path in listed:
            die(f"{args.crate} manifest has an invalid/duplicate file entry {entry!r}")
        listed.add(path)
        data = files.get(f"native/{path}")
        if data is None:
            die(f"{args.crate} is missing native/{path} listed in its manifest")
        digest = hashlib.sha256(data).hexdigest()
        if digest != entry.get("sha256") or len(data) != entry.get("bytes"):
            die(f"{args.crate} native/{path} does not match its manifest hash/size")
    for required in (
        "native/include/libtorrent/ns_version.hpp",
        "native/include/boost/version.hpp",
        "native/include/openssl/ssl.h",
        "native/share/licenses/Boost.txt",
        "native/share/licenses/OpenSSL.txt",
        "native/share/licenses/libtorrent-ns.txt",
    ):
        if required not in files:
            die(f"{args.crate} is missing {required}")
    print(f"verified {args.crate}: {len(listed)} manifest files, {manifest.get('target')}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
