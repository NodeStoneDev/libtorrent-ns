#!/usr/bin/env python3
"""Copy only the Boost headers referenced by the installed libtorrent headers.

The compiler's own dependency scanner resolves platform and configuration
conditionals for the target being built. We preprocess one translation unit
containing every installed libtorrent header with the full Boost include tree,
then copy the headers the compiler actually opened from the pinned Boost tree.
"""

from __future__ import annotations

import argparse
import os
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path


def die(message: str) -> None:
    print(f"collect-boost-headers: {message}", file=sys.stderr)
    raise SystemExit(1)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--boost-include", required=True, type=Path)
    parser.add_argument("--lt-include", required=True, type=Path)
    parser.add_argument("--openssl-include", required=True, type=Path)
    parser.add_argument("--cxx", required=True)
    parser.add_argument("--cxxflags", default="")
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()

    boost_root = args.boost_include.resolve()
    lt_root = args.lt_include.resolve()
    openssl_root = args.openssl_include.resolve()
    out_root = args.out.resolve()
    if not (boost_root / "boost/version.hpp").is_file():
        die(f"{boost_root} does not contain boost/version.hpp")

    headers = sorted(
        path.relative_to(lt_root).as_posix()
        for path in (lt_root / "libtorrent").rglob("*")
        if path.is_file() and path.suffix in {".h", ".hpp", ".hxx"}
    )
    if not headers:
        die(f"no libtorrent headers under {lt_root}")

    with tempfile.TemporaryDirectory(prefix="lt-boost-closure-") as temp:
        temp_path = Path(temp)
        source = temp_path / "all_headers.cpp"
        source.write_text(
            "\n".join(f"#include <{header}>" for header in headers) + "\n",
            encoding="utf-8",
        )
        is_msvc = Path(args.cxx).name.lower() in {"cl", "cl.exe"}
        if is_msvc:
            command = [
                args.cxx,
                "/nologo",
                "/std:c++17",
                "/c",
                "/EHsc",
                "/showIncludes",
                *shlex.split(args.cxxflags),
                "/I",
                str(lt_root),
                "/I",
                str(boost_root),
                "/I",
                str(openssl_root),
                "/Fo" + str(temp_path / "all_headers.obj"),
                str(source),
            ]
        else:
            command = [
                args.cxx,
                "-std=c++17",
                "-M",
                "-MG",
                "-H",
                "-x",
                "c++",
                *shlex.split(args.cxxflags),
                "-I",
                str(lt_root),
                "-I",
                str(boost_root),
                "-I",
                str(openssl_root),
                str(source),
            ]
        result = subprocess.run(
            command,
            cwd=temp_path,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        # Some installed headers intentionally #error (deprecated headers, or
        # features not available on this target). Their included headers are
        # still visited by the dependency-only preprocessor; smoke compilation
        # later verifies the final set.
        if is_msvc:
            include_lines = [
                line.split("Note: including file:", 1)[1].strip()
                for line in (result.stdout + "\n" + result.stderr).splitlines()
                if "Note: including file:" in line
            ]
        else:
            include_lines = result.stderr.splitlines()
            if not include_lines:
                die(f"{args.cxx} produced no -H include trace (exit {result.returncode})")

    selected: set[Path] = set()
    for line in include_lines:
        if is_msvc:
            line = line.strip()
        if is_msvc:
            candidate_text = line
        else:
            stripped = line.lstrip(".")
            if len(stripped) == len(line):
                continue
            candidate_text = stripped.strip()
        if not candidate_text:
            continue
        try:
            candidate = Path(candidate_text).resolve()
            relative = candidate.relative_to(boost_root)
        except (OSError, ValueError):
            # Compilers on Windows may print native drive paths while the
            # MSYS Python process sees POSIX-style roots. Try every suffix
            # beginning with boost/ against the pinned tree instead of
            # guessing where the printed path's prefix ends.
            normalized = candidate_text.replace("\\", "/")
            parts = [
                piece
                for piece in normalized.split("/")
                if piece not in {"", ".", ".."}
            ]
            relative = None
            for index, piece in enumerate(parts):
                if piece.lower() != "boost":
                    continue
                candidate_relative = Path(*parts[index:])
                if (boost_root / candidate_relative).is_file():
                    relative = candidate_relative
                    break
            if relative is None:
                continue
            candidate = boost_root / relative
        if relative.parts and relative.parts[0] == "boost" and candidate.is_file():
            selected.add(relative)

    if not selected:
        excerpt = "\n".join(result.stderr.splitlines()[:12])
        die(
            f"no Boost headers were discovered under {boost_root} "
            f"(exit {result.returncode}):\n{excerpt}"
        )
    for relative in sorted(selected):
        destination = out_root / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes((boost_root / relative).read_bytes())

    total = sum((out_root / rel).stat().st_size for rel in selected)
    print(
        f"collected {len(selected)} Boost headers from {len(headers)} libtorrent headers "
        f"({total / (1024 * 1024):.2f} MiB)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
