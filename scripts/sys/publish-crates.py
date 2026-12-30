#!/usr/bin/env python3
"""Publish the eight libtorrent-ns-sys crates with checksum-based idempotency.

Usage: publish-crates.py <release-tag-or-version> <crates-dir>
Requires CARGO_REGISTRY_TOKEN in the environment (never printed).
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

USER_AGENT = "nodestone-libtorrent-ns-sys-release (github.com/NodeStoneDev/libtorrent-ns)"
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
    print(f"sys/publish-crates: {message}", file=sys.stderr)
    raise SystemExit(1)


def note(message: str) -> None:
    print(f"sys/publish-crates: {message}", flush=True)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def registry_version(name: str, version: str) -> str | None:
    url = f"https://crates.io/api/v1/crates/{name}/{version}"
    request = urllib.request.Request(url, headers={"User-Agent": USER_AGENT, "Accept": "application/json"})
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            data = json.load(response)
    except urllib.error.HTTPError as error:
        if error.code == 404:
            return None
        raise
    checksum = data.get("version", {}).get("checksum")
    if not isinstance(checksum, str) or len(checksum) != 64:
        die(f"crates.io returned no usable checksum for {name} {version}")
    return checksum.lower()


def wait_for_version(name: str, version: str, expected: str) -> None:
    deadline = time.monotonic() + 180
    last_error: str | None = None
    while time.monotonic() < deadline:
        try:
            published = registry_version(name, version)
            if published is not None:
                if published != expected:
                    die(
                        f"{name} {version} is published with checksum {published}, "
                        f"but the release artifact is {expected}"
                    )
                return
        except Exception as error:  # network/HTTP errors are retried until the deadline
            last_error = str(error)
        time.sleep(5)
    detail = f" (last error: {last_error})" if last_error else ""
    die(f"timed out waiting for {name} {version} to appear on crates.io{detail}")


def publish_one(name: str, version: str, artifact: Path, token: str) -> None:
    expected = sha256_file(artifact)
    published = registry_version(name, version)
    if published is not None:
        if published != expected:
            die(
                f"{name} {version} already exists with checksum {published}, "
                f"but the release artifact is {expected}"
            )
        note(f"skip {name} {version} (already published, checksum matches)")
        return

    note(f"publish {name} {version}")
    with tempfile.TemporaryDirectory(prefix=f"publish-{name}-") as temp:
        root = Path(temp)
        with tarfile.open(artifact, "r:gz") as archive:
            archive.extractall(root, filter="data")
        manifests = sorted(root.glob(f"{name}-{version}/Cargo.toml"))
        if len(manifests) != 1:
            die(f"{artifact} does not contain {name}-{version}/Cargo.toml")
        # Keep the executable bit on shared libraries before Cargo repacks the
        # extracted crate for upload. Without this, Linux/macOS cargo publish
        # can turn native/lib/*.so or *.dylib into mode 0644.
        native_lib = manifests[0].parent / "native/lib"
        if native_lib.is_dir():
            for library in native_lib.iterdir():
                if library.is_file() and (
                    library.name.endswith(".dylib") or ".so" in library.name
                ):
                    library.chmod(0o755)
        env = os.environ.copy()
        env["CARGO_REGISTRY_TOKEN"] = token
        result = subprocess.run(
            [
                "cargo",
                "publish",
                "--manifest-path",
                str(manifests[0]),
                "--allow-dirty",
                "--no-verify",
            ],
            cwd=manifests[0].parent,
            env=env,
        )
        if result.returncode != 0:
            die(f"cargo publish failed for {name} {version} (exit {result.returncode})")

    # crates.io can serve the version metadata before the sparse index has
    # caught up; a short wait plus an API poll makes the next platform/final
    # crate resolution reliable.
    time.sleep(5)
    wait_for_version(name, version, expected)
    note(f"verified {name} {version} ({expected[:12]}…)")


def main() -> int:
    if len(sys.argv) != 3:
        die("usage: publish-crates.py <release-tag-or-version> <crates-dir>")
    release = sys.argv[1]
    version = release.removeprefix("ns-v")
    crates_dir = Path(sys.argv[2])
    token = os.environ.get("CARGO_REGISTRY_TOKEN", "")
    if not token:
        die("CARGO_REGISTRY_TOKEN is required")

    ordered = [f"libtorrent-ns-sys-{platform}" for platform in PLATFORMS]
    ordered.append("libtorrent-ns-sys")
    for name in ordered:
        artifact = crates_dir / f"{name}-{version}.crate"
        if not artifact.is_file():
            die(f"missing release crate {artifact}")
        publish_one(name, version, artifact, token)
    note(f"all eight crates for {version} are published and checksum-verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
