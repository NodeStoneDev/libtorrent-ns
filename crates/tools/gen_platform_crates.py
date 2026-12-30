#!/usr/bin/env python3
"""Generate the seven checked-in platform crate templates.

The generated crate directories contain manifests, build scripts and small
Rust stubs only. Native payloads under each crate's native/ directory are
produced by scripts/sys/pack-prefix.py and are never committed.
"""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

TARGETS = [
    ("linux-x64", "linux_x64", "x86_64-unknown-linux-gnu", "Linux x86_64 (glibc)"),
    ("linux-arm64", "linux_arm64", "aarch64-unknown-linux-gnu", "Linux aarch64 (glibc)"),
    ("windows-x64", "windows_x64", "x86_64-pc-windows-gnu", "Windows x86_64 (GNU)"),
    (
        "windows-x64-msvc",
        "windows_x64_msvc",
        "x86_64-pc-windows-msvc",
        "Windows x86_64 (MSVC)",
    ),
    (
        "windows-arm64",
        "windows_arm64",
        "aarch64-pc-windows-gnullvm",
        "Windows aarch64 (gnullvm)",
    ),
    ("macos-x64", "macos_x64", "x86_64-apple-darwin", "macOS x86_64"),
    ("macos-arm64", "macos_arm64", "aarch64-apple-darwin", "macOS arm64"),
]

CARGO_TOML = """[package]
name = "libtorrent-ns-sys-@ID@"
version.workspace = true
edition.workspace = true
rust-version.workspace = true
license = "BSD-3-Clause AND BSL-1.0 AND Apache-2.0"
repository.workspace = true
description = "Native libtorrent-ns libraries and headers for @TRIPLE@"
links = "libtorrent_ns_sys_@KEY@"
build = "build.rs"
include = ["Cargo.toml", "build.rs", "src/**", "native/**", "README.md", "LICENSE", "NOTICE"]

[dependencies]
"""

README = """# libtorrent-ns-sys-@ID@

这是面向 `@TRIPLE@`（@DESCRIPTION@）的原生负载包，由带标签的 libtorrent-ns
发布构建生成。

本 crate 是 [`libtorrent-ns-sys`](https://crates.io/crates/libtorrent-ns-sys)
的实现细节。请依赖主 crate，不要直接选择平台 crate；所有平台 crate 会与
`libtorrent-ns-sys` 同版本发布。

本 crate 不提供 Rust FFI 绑定。`native/` 目录包含完整、自包含的原生前缀：
libtorrent-ns、Boost 和 OpenSSL 头文件，libtorrent-ns 动态库（以及 Windows
所需运行时 DLL）、许可证和 `share/libtorrent-ns/manifest.json`。
"""

LIB_RS = """//! Native payload for `@TRIPLE@`; select it through `libtorrent-ns-sys`.

#![no_std]
"""

NOTICE = """libtorrent-ns is licensed under the BSD 3-Clause License; see LICENSE.

Bundled third-party components:

* Boost headers, licensed under the Boost Software License 1.0. The complete
  license text is in native/share/licenses/Boost.txt.
* OpenSSL, licensed under the Apache License 2.0. The complete license text is
  in native/share/licenses/OpenSSL.txt.

See native/share/libtorrent-ns/manifest.json for versions, checksums and the
exact target triple of this payload.
"""

BUILD_RS = r'''//! Validate the packaged native payload and forward its metadata to Cargo.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};

const TARGET_TRIPLE: &str = "@TRIPLE@";

fn fail(message: impl AsRef<str>) -> ! {
    panic!(
        "libtorrent-ns-sys-@ID@: {}\n\
         The published .crate must contain its complete native/ payload. \
         A source checkout needs scripts/sys/pack-prefix.py to populate it first.",
        message.as_ref()
    )
}

fn read_info(path: &Path) -> Vec<(String, String)> {
    let text = fs::read_to_string(path).unwrap_or_else(|e| {
        fail(format!(
            "cannot read build metadata {}: {e}",
            path.display()
        ))
    });
    let mut out = Vec::new();
    for (index, line) in text.lines().enumerate() {
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let (key, value) = line
            .split_once('=')
            .unwrap_or_else(|| fail(format!("{}:{}: expected key=value", path.display(), index + 1)));
        out.push((key.trim().to_string(), value.trim().to_string()));
    }
    out
}

fn need(info: &[(String, String)], key: &str) -> String {
    info.iter()
        .find(|(k, _)| k == key)
        .map(|(_, v)| v.clone())
        .unwrap_or_else(|| fail(format!("build metadata is missing `{key}`")))
}

fn require_file(path: &Path) {
    if !path.is_file() {
        fail(format!("required payload file is missing: {}", path.display()));
    }
}

fn main() {
    let manifest_dir = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR"));
    let prefix = manifest_dir.join("native");
    let info_path = prefix.join("share/libtorrent-ns/build-info.txt");
    println!("cargo:rerun-if-changed={}", info_path.display());
    println!(
        "cargo:rerun-if-changed={}",
        prefix.join("share/libtorrent-ns/manifest.json").display()
    );

    let info = read_info(&info_path);
    let release = need(&info, "release");
    let target = need(&info, "target");
    let upstream_version = need(&info, "upstream_version");
    let commit = need(&info, "commit");
    let ns_abi: u32 = need(&info, "ns_abi")
        .parse()
        .unwrap_or_else(|_| fail("build metadata has a non-numeric ns_abi"));
    let trim_level: u8 = need(&info, "trim_level")
        .parse()
        .unwrap_or_else(|_| fail("build metadata has a non-numeric trim_level"));

    if release != env!("CARGO_PKG_VERSION") {
        fail(format!(
            "payload release {release} does not match crate version {}",
            env!("CARGO_PKG_VERSION")
        ));
    }
    if target != TARGET_TRIPLE {
        fail(format!(
            "payload is for {target}, but this crate is for {TARGET_TRIPLE}"
        ));
    }

    for rel in [
        "include/libtorrent/ns_version.hpp",
        "include/libtorrent/version.hpp",
        "include/libtorrent/session.hpp",
        "include/boost/version.hpp",
        "include/openssl/ssl.h",
        "share/libtorrent-ns/manifest.json",
    ] {
        require_file(&prefix.join(rel));
    }
    require_file(&manifest_dir.join("LICENSE"));
    require_file(&manifest_dir.join("NOTICE"));

    let lib_dir = {
        let lib = prefix.join("lib");
        let lib64 = prefix.join("lib64");
        if lib.is_dir() {
            lib
        } else if lib64.is_dir() {
            lib64
        } else {
            fail(format!(
                "payload has no lib/ or lib64/ directory under {}",
                prefix.display()
            ))
        }
    };
    for entry in need(&info, "link_files").split(',').filter(|s| !s.is_empty()) {
        require_file(&lib_dir.join(entry));
    }

    println!("cargo:prefix={}", prefix.display());
    println!("cargo:release={release}");
    println!("cargo:upstream_version={upstream_version}");
    println!("cargo:target={target}");
    println!("cargo:commit={commit}");
    println!("cargo:ns_abi={ns_abi}");
    println!("cargo:trim_level={trim_level}");
}
'''


def main() -> None:
    for crate_id, key, triple, description in TARGETS:
        directory = ROOT / "platforms" / crate_id
        src = directory / "src"
        src.mkdir(parents=True, exist_ok=True)
        replacements = {
            "@ID@": crate_id,
            "@KEY@": key,
            "@TRIPLE@": triple,
            "@DESCRIPTION@": description,
        }

        def render(text: str) -> str:
            for marker, value in replacements.items():
                text = text.replace(marker, value)
            return text

        (directory / "Cargo.toml").write_text(render(CARGO_TOML), encoding="utf-8", newline="\n")
        (directory / "README.md").write_text(render(README), encoding="utf-8", newline="\n")
        (directory / "src" / "lib.rs").write_text(render(LIB_RS), encoding="utf-8", newline="\n")
        (directory / "NOTICE").write_text(render(NOTICE), encoding="utf-8", newline="\n")
        (directory / "build.rs").write_text(render(BUILD_RS), encoding="utf-8", newline="\n")
        license_text = (ROOT / "libtorrent-ns-sys" / "LICENSE").read_text(encoding="utf-8")
        (directory / "LICENSE").write_text(license_text, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
