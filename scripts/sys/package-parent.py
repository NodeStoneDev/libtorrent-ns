#!/usr/bin/env python3
"""Package the parent crate before its platform crates exist on crates.io.

Cargo insists on resolving every version-only dependency while preparing the
parent package, even with --no-verify. A tiny temporary sparse registry exposes
the already-packaged platform .crate files from this workflow run so packaging
is offline with respect to the real crates.io index and produces the same
normalized parent .crate that cargo package would create after publication.
"""

from __future__ import annotations

import argparse
import hashlib
import http.server
import json
import shutil
import subprocess
import tarfile
import tempfile
import threading
from pathlib import Path
from urllib.parse import unquote, urlparse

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
    raise SystemExit(f"sys/package-parent: {message}")


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def index_relative_path(name: str) -> str:
    lowered = name.lower()
    if len(lowered) == 1:
        return f"1/{lowered}"
    if len(lowered) == 2:
        return f"2/{lowered}"
    if len(lowered) == 3:
        return f"3/{lowered[0]}/{lowered}"
    return f"{lowered[:2]}/{lowered[2:4]}/{lowered}"


def make_handler(index_root: Path, crate_dir: Path):
    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler API
            path = unquote(urlparse(self.path).path)
            if path.startswith("/index/"):
                candidate = (index_root / path[len("/index/") :]).resolve()
                try:
                    candidate.relative_to(index_root)
                except ValueError:
                    self.send_error(404)
                    return
                if candidate.is_file():
                    self.send_response(200)
                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Content-Length", str(candidate.stat().st_size))
                    self.end_headers()
                    self.wfile.write(candidate.read_bytes())
                else:
                    self.send_error(404)
                return
            if path.startswith("/dl/"):
                parts = path.split("/")
                if len(parts) == 5 and parts[4] == "download":
                    candidate = (crate_dir / f"{parts[2]}-{parts[3]}.crate").resolve()
                    try:
                        candidate.relative_to(crate_dir)
                    except ValueError:
                        self.send_error(404)
                        return
                    if candidate.is_file():
                        self.send_response(200)
                        self.send_header("Content-Type", "application/octet-stream")
                        self.send_header("Content-Length", str(candidate.stat().st_size))
                        self.end_headers()
                        self.wfile.write(candidate.read_bytes())
                        return
                self.send_error(404)
                return
            self.send_error(404)

        def log_message(self, fmt: str, *args: object) -> None:
            pass

    return Handler


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--crate-dir", required=True, type=Path)
    parser.add_argument("--version", required=True)
    parser.add_argument("--manifest-path", default="crates/Cargo.toml", type=Path)
    parser.add_argument("--package", default="libtorrent-ns-sys")
    args = parser.parse_args()
    crate_dir = args.crate_dir.resolve()
    manifest_path = args.manifest_path.resolve()

    platform_crates = {}
    for platform in PLATFORMS:
        name = f"libtorrent-ns-sys-{platform}"
        crate = crate_dir / f"{name}-{args.version}.crate"
        if not crate.is_file():
            die(f"missing platform crate {crate}")
        platform_crates[name] = crate

    with tempfile.TemporaryDirectory(prefix="sys-parent-registry-") as temp:
        temp_path = Path(temp)
        index_root = temp_path / "index"
        index_root.mkdir()
        server = http.server.ThreadingHTTPServer(
            ("127.0.0.1", 0), make_handler(index_root, crate_dir)
        )
        port = server.server_address[1]
        config = {
            "dl": f"http://127.0.0.1:{port}/dl/{{crate}}/{{version}}/download",
            "api": None,
        }
        (index_root / "config.json").write_text(json.dumps(config), encoding="utf-8")
        for name, crate_path in platform_crates.items():
            relative = index_relative_path(name)
            target = index_root / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            entry = {
                "name": name,
                "vers": args.version,
                "deps": [],
                "cksum": sha256_file(crate_path),
                "features": {},
                "yanked": False,
            }
            target.write_text(json.dumps(entry) + "\n", encoding="utf-8")

        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            command = [
                "cargo",
                "package",
                "--manifest-path",
                str(manifest_path),
                "-p",
                args.package,
                "--allow-dirty",
                "--no-verify",
                "--config",
                'source.crates-io.replace-with="local"',
                "--config",
                f'source.local.registry="sparse+http://127.0.0.1:{port}/index/"',
            ]
            print("sys/package-parent: running cargo package against temporary registry", flush=True)
            result = subprocess.run(command)
            if result.returncode != 0:
                die(f"cargo package failed with exit {result.returncode}")
            # Cargo's target directory is at the workspace root (crates/target).
            workspace_root = manifest_path.parent
            produced = workspace_root / "target/package" / f"{args.package}-{args.version}.crate"
            if not produced.is_file():
                die(f"cargo package did not produce {produced}")
            destination = crate_dir / produced.name
            # Canonicalize once by repackaging the extracted package. This makes
            # the release .crate byte-identical to the later cargo publish upload.
            canonical_root = temp_path / "canonical"
            canonical_root.mkdir()
            with tarfile.open(produced, "r:gz") as archive:
                archive.extractall(canonical_root, filter="data")
            package_dir = canonical_root / f"{args.package}-{args.version}"
            canonical_command = [
                "cargo",
                "package",
                "--manifest-path",
                str(package_dir / "Cargo.toml"),
                "--allow-dirty",
                "--no-verify",
                "--config",
                'source.crates-io.replace-with="local"',
                "--config",
                f'source.local.registry="sparse+http://127.0.0.1:{port}/index/"',
            ]
            print("sys/package-parent: canonicalizing parent archive", flush=True)
            result = subprocess.run(canonical_command, cwd=package_dir)
            if result.returncode != 0:
                die(f"parent canonicalization failed with exit {result.returncode}")
            canonical = package_dir / "target/package" / f"{args.package}-{args.version}.crate"
            if not canonical.is_file():
                die(f"parent canonicalization did not produce {canonical}")
            shutil.copy2(canonical, destination)
        finally:
            server.shutdown()
            server.server_close()
        print(f"sys/package-parent: packaged {destination}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
