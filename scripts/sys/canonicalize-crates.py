#!/usr/bin/env python3
"""Canonicalize platform .crate files so later cargo publish is byte-stable.

Cargo package run in a source checkout writes the original manifest to
Cargo.toml.orig. Publishing the extracted package normalizes that file once
more, which changes the archive checksum. Unpacking and repackaging here once
makes the release artifact byte-identical to what cargo publish later uploads,
so crates.io checksums can be compared with the GitHub Release artifact.
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import tarfile
import tempfile
from pathlib import Path

PLATFORMS = [
    "linux-x64",
    "linux-arm64",
    "macos-x64",
    "macos-arm64",
    "windows-x64",
    "windows-x64-msvc",
    "windows-arm64",
]


def die(message: str) -> None:
    raise SystemExit(f"sys/canonicalize-crates: {message}")


def canonicalize(crate: Path, name: str, version: str) -> None:
    with tempfile.TemporaryDirectory(prefix=f"canonicalize-{name}-") as temp:
        root = Path(temp)
        with tarfile.open(crate, "r:gz") as archive:
            archive.extractall(root, filter="data")
        package_dir = root / f"{name}-{version}"
        if not (package_dir / "Cargo.toml").is_file():
            die(f"{crate} does not contain {name}-{version}/Cargo.toml")
        # Artifact transfer does not preserve Unix permission bits. Cargo only
        # keeps the user execute bit when repacking, so restore it explicitly
        # or the published shared library becomes 0644.
        native_lib = package_dir / "native/lib"
        if native_lib.is_dir():
            for library in native_lib.iterdir():
                if library.is_file() and (
                    library.name.endswith(".dylib") or ".so" in library.name
                ):
                    library.chmod(0o755)
        result = subprocess.run(
            [
                "cargo",
                "package",
                "--manifest-path",
                str(package_dir / "Cargo.toml"),
                "--allow-dirty",
                "--no-verify",
            ],
            cwd=package_dir,
        )
        if result.returncode != 0:
            die(f"cargo package failed while canonicalizing {name} (exit {result.returncode})")
        produced = package_dir / "target/package" / f"{name}-{version}.crate"
        if not produced.is_file():
            die(f"canonicalization did not produce {produced}")
        shutil.copy2(produced, crate)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--crate-dir", required=True, type=Path)
    parser.add_argument("--version", required=True)
    args = parser.parse_args()
    for platform in PLATFORMS:
        name = f"libtorrent-ns-sys-{platform}"
        crate = args.crate_dir / f"{name}-{args.version}.crate"
        if not crate.is_file():
            die(f"missing platform crate {crate}")
        canonicalize(crate, name, args.version)
        print(f"canonicalized {crate}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
