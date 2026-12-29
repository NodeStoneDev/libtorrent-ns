//! Validate the packaged native payload and forward its metadata to Cargo.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};

const TARGET_TRIPLE: &str = "aarch64-pc-windows-gnullvm";

fn fail(message: impl AsRef<str>) -> ! {
    panic!(
        "libtorrent-ns-sys-windows-arm64: {}\n\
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
        let (key, value) = line.split_once('=').unwrap_or_else(|| {
            fail(format!(
                "{}:{}: expected key=value",
                path.display(),
                index + 1
            ))
        });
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
        fail(format!(
            "required payload file is missing: {}",
            path.display()
        ));
    }
}

fn main() {
    let manifest_dir =
        PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR"));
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
    for entry in need(&info, "link_files")
        .split(',')
        .filter(|s| !s.is_empty())
    {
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
