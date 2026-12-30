#!/usr/bin/env python3
"""Assemble GitHub Release assets from packaged crates and platform payloads."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import shutil
import tarfile
import uuid
from datetime import datetime, timezone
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
SOURCE_DATE_EPOCH = int(os.environ.get("SOURCE_DATE_EPOCH", "0"))


def die(message: str) -> None:
    raise SystemExit(f"sys/make-release-assets: {message}")


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def write_tarball(native: Path, destination: Path) -> None:
    files = sorted(
        path for path in native.rglob("*") if path.is_file() and not path.is_symlink()
    )
    if native.is_symlink() or any(path.is_symlink() for path in native.rglob("*")):
        die(f"{native} contains a symlink; platform payloads must be self-contained")
    if not files:
        die(f"{native} has no payload files")
    with destination.open("wb") as raw:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=SOURCE_DATE_EPOCH) as gz:
            with tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as archive:
                for path in files:
                    relative = path.relative_to(native).as_posix()
                    info = archive.gettarinfo(
                        str(path), arcname=relative
                    )
                    info.uid = 0
                    info.gid = 0
                    info.uname = ""
                    info.gname = ""
                    info.mtime = SOURCE_DATE_EPOCH
                    # GitHub artifact transfer strips executable bits from the
                    # native payload. Set archive modes explicitly instead of
                    # relying on the staging filesystem.
                    name = Path(relative).name
                    if relative.startswith("lib/") and (
                        name.endswith(".dylib") or ".so" in name
                    ):
                        info.mode = 0o755
                    else:
                        info.mode = 0o644
                    with path.open("rb") as stream:
                        archive.addfile(info, stream)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--version", required=True)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--crates-dir", required=True, type=Path)
    parser.add_argument("--platforms-dir", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()

    out: Path = args.out
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)

    crate_names = [f"libtorrent-ns-sys-{platform}" for platform in PLATFORMS]
    crate_names.append("libtorrent-ns-sys")
    for name in crate_names:
        source = args.crates_dir / f"{name}-{args.version}.crate"
        if not source.is_file():
            die(f"missing crate {source}")
        shutil.copy2(source, out / source.name)

    platform_components = []
    for platform in PLATFORMS:
        native = args.platforms_dir / platform / "native"
        if not native.is_dir():
            die(f"missing packed payload {native}")
        tarball = out / f"libtorrent-ns-sys-{args.version}-{platform}.tar.gz"
        write_tarball(native, tarball)
        platform_components.append(
            {
                "type": "library",
                "bom-ref": f"payload:{platform}",
                "name": f"libtorrent-ns-sys-{platform}-native",
                "version": args.version,
                "scope": "required",
                "hashes": [{"alg": "SHA-256", "content": sha256_file(tarball)}],
                "properties": [
                    {"name": "nodestone:target", "value": platform},
                    {"name": "nodestone:trim-level", "value": "0"},
                ],
            }
        )

    timestamp = datetime.fromtimestamp(SOURCE_DATE_EPOCH, tz=timezone.utc).isoformat()
    sbom = {
        "bomFormat": "CycloneDX",
        "specVersion": "1.5",
        "serialNumber": "urn:uuid:"
        + str(uuid.uuid5(uuid.NAMESPACE_URL, f"libtorrent-ns-sys:{args.version}:{args.commit}")),
        "version": 1,
        "metadata": {
            "timestamp": timestamp,
            "tools": [{"name": "libtorrent-ns-sys/make-release-assets.py"}],
            "component": {
                "type": "library",
                "bom-ref": "libtorrent-ns-sys",
                "name": "libtorrent-ns-sys",
                "version": args.version,
                "supplier": {"name": "NodeStoneDev"},
                "licenses": [{"license": {"id": "MIT"}}],
                "externalReferences": [
                    {"type": "vcs", "url": "https://github.com/NodeStoneDev/libtorrent-ns"}
                ],
            },
            "properties": [
                {"name": "nodestone:source-commit", "value": args.commit},
                {"name": "nodestone:libtorrent-ns-version", "value": args.version},
            ],
        },
        "components": [
            {
                "type": "library",
                "bom-ref": "libtorrent-ns",
                "name": "libtorrent-ns",
                "version": args.version,
                "supplier": {"name": "NodeStoneDev"},
                "licenses": [{"license": {"id": "BSD-3-Clause"}}],
                "externalReferences": [
                    {"type": "vcs", "url": "https://github.com/NodeStoneDev/libtorrent-ns"}
                ],
            },
            {
                "type": "library",
                "bom-ref": "libtorrent",
                "name": "libtorrent",
                "version": "2.1.3",
                "licenses": [{"license": {"id": "BSD-3-Clause"}}],
            },
            {
                "type": "library",
                "bom-ref": "boost",
                "name": "Boost",
                "version": "1.92.0",
                "licenses": [{"license": {"id": "BSL-1.0"}}],
            },
            {
                "type": "library",
                "bom-ref": "openssl",
                "name": "OpenSSL",
                "version": "3.6.2",
                "licenses": [{"license": {"id": "Apache-2.0"}}],
                "properties": [{"name": "nodestone:linkage", "value": "static"}],
            },
            *platform_components,
        ],
    }
    sbom_path = out / "sbom.cdx.json"
    sbom_path.write_text(json.dumps(sbom, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    assets = sorted(path for path in out.iterdir() if path.is_file() and path.name != "SHA256SUMS")
    lines = [f"{sha256_file(path)}  {path.name}" for path in assets]
    (out / "SHA256SUMS").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"assembled {len(assets)} release assets in {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
