//! Select and validate the native libtorrent-ns payload.
//!
//! This script never downloads anything. It either validates the target
//! platform crate selected by Cargo or an explicit local prefix supplied by
//! the developer.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};

const EXPECTED_NS_ABI: u32 = 1;

#[derive(Clone, Copy)]
struct Platform {
    id: &'static str,
    key: &'static str,
    triple: &'static str,
}

const PLATFORMS: &[Platform] = &[
    Platform {
        id: "linux-x64",
        key: "linux_x64",
        triple: "x86_64-unknown-linux-gnu",
    },
    Platform {
        id: "linux-arm64",
        key: "linux_arm64",
        triple: "aarch64-unknown-linux-gnu",
    },
    Platform {
        id: "windows-x64",
        key: "windows_x64",
        triple: "x86_64-pc-windows-gnu",
    },
    Platform {
        id: "windows-x64-msvc",
        key: "windows_x64_msvc",
        triple: "x86_64-pc-windows-msvc",
    },
    Platform {
        id: "windows-arm64",
        key: "windows_arm64",
        triple: "aarch64-pc-windows-gnullvm",
    },
    Platform {
        id: "macos-x64",
        key: "macos_x64",
        triple: "x86_64-apple-darwin",
    },
    Platform {
        id: "macos-arm64",
        key: "macos_arm64",
        triple: "aarch64-apple-darwin",
    },
];

struct Resolved {
    prefix: PathBuf,
    lib_dir: PathBuf,
    release: String,
    upstream_version: String,
    ns_abi: u32,
    trim_level: u8,
    commit: String,
    source: &'static str,
    target: String,
}

fn fail(message: impl AsRef<str>) -> ! {
    panic!(
        "libtorrent-ns-sys: {}\n\
         Supported prebuilt targets: linux-x64, linux-arm64, windows-x64, \
         windows-x64-msvc, windows-arm64 (GNU/gnullvm), macos-x64, macos-arm64.\n\
         For a self-built prefix set NODESTONE_LIBTORRENT_NS_PREFIX.",
        message.as_ref()
    )
}

fn platform_for_target() -> Option<Platform> {
    let os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    let arch = env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();
    let env_name = env::var("CARGO_CFG_TARGET_ENV").unwrap_or_default();
    let id = match (os.as_str(), arch.as_str(), env_name.as_str()) {
        ("linux", "x86_64", "gnu") => "linux-x64",
        ("linux", "aarch64", "gnu") => "linux-arm64",
        ("windows", "x86_64", "gnu") => "windows-x64",
        ("windows", "x86_64", "msvc") => "windows-x64-msvc",
        ("windows", "aarch64", "gnu") => "windows-arm64",
        ("macos", "x86_64", _) => "macos-x64",
        ("macos", "aarch64", _) => "macos-arm64",
        _ => return None,
    };
    PLATFORMS.iter().copied().find(|p| p.id == id)
}

fn meta_var(platform: Platform, key: &str) -> Option<String> {
    let name = format!(
        "DEP_LIBTORRENT_NS_SYS_{}_{}",
        platform.key.to_ascii_uppercase(),
        key.to_ascii_uppercase()
    );
    env::var(&name).ok().filter(|v| !v.is_empty())
}

fn read_text(path: &Path) -> Result<String, String> {
    fs::read_to_string(path).map_err(|e| format!("cannot read {}: {e}", path.display()))
}

fn parse_string_define(header: &str, name: &str) -> Option<String> {
    for line in header.lines() {
        let Some(rest) = line.trim().strip_prefix("#define") else {
            continue;
        };
        let rest = rest.trim_start();
        let mut parts = rest.splitn(2, char::is_whitespace);
        if parts.next()? != name {
            continue;
        }
        let value = parts.next()?.trim();
        return Some(
            value
                .strip_prefix('"')
                .and_then(|v| v.strip_suffix('"'))
                .unwrap_or(value)
                .to_string(),
        );
    }
    None
}

fn parse_int_define(header: &str, name: &str) -> Option<u32> {
    for line in header.lines() {
        let Some(rest) = line.trim().strip_prefix("#define") else {
            continue;
        };
        let rest = rest.trim_start();
        let mut parts = rest.split_whitespace();
        if parts.next()? != name {
            continue;
        }
        let value = parts.next()?;
        let value = value.trim_end_matches(|c: char| c.is_ascii_alphabetic());
        return value.parse().ok();
    }
    None
}

fn read_key_values(path: &Path) -> Result<Vec<(String, String)>, String> {
    let text = read_text(path)?;
    let mut out = Vec::new();
    for (index, line) in text.lines().enumerate() {
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let (key, value) = line
            .split_once('=')
            .ok_or_else(|| format!("{}:{}: expected key=value", path.display(), index + 1))?;
        out.push((key.trim().to_string(), value.trim().to_string()));
    }
    Ok(out)
}

fn value_of(pairs: &[(String, String)], key: &str) -> Option<String> {
    pairs.iter().find(|(k, _)| k == key).map(|(_, v)| v.clone())
}

fn parse_trim_stamp(prefix: &Path) -> Result<u8, String> {
    let stamp = prefix.join("share/nodestone/libtorrent-trim.txt");
    let pairs = read_key_values(&stamp)
        .map_err(|e| format!("{e}; the prefix must carry the libtorrent-ns trim stamp"))?;
    let value = value_of(&pairs, "level")
        .ok_or_else(|| format!("{} does not contain level=", stamp.display()))?;
    let level: u8 = value
        .parse()
        .map_err(|_| format!("{}: invalid trim level `{value}`", stamp.display()))?;
    if level > 2 {
        return Err(format!("{}: trim level must be 0, 1 or 2", stamp.display()));
    }
    Ok(level)
}

fn find_lib_dir(prefix: &Path) -> Result<PathBuf, String> {
    for name in ["lib", "lib64"] {
        let dir = prefix.join(name);
        if dir.is_dir() {
            return Ok(dir);
        }
    }
    Err(format!(
        "{} has no lib/ or lib64/ directory",
        prefix.display()
    ))
}

fn check_native_library(prefix: &Path, lib_dir: &Path) -> Result<(), String> {
    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    let entries =
        fs::read_dir(lib_dir).map_err(|e| format!("cannot read {}: {e}", lib_dir.display()))?;
    let names: Vec<String> = entries
        .filter_map(Result::ok)
        .filter_map(|e| e.file_name().into_string().ok())
        .collect();
    let has_lib = match target_os.as_str() {
        "windows" => names.iter().any(|n| {
            n == "libtorrent-rasterbar.dll.a"
                || n == "libtorrent-rasterbar.a"
                || n == "libtorrent-rasterbar.lib"
                || n == "torrent-rasterbar.lib"
        }),
        "macos" => names.iter().any(|n| {
            n == "libtorrent-rasterbar.dylib"
                || n.starts_with("libtorrent-rasterbar.") && n.ends_with(".dylib")
        }),
        _ => names
            .iter()
            .any(|n| n == "libtorrent-rasterbar.so" || n.starts_with("libtorrent-rasterbar.so.")),
    };
    if !has_lib {
        return Err(format!(
            "{} does not contain a libtorrent-rasterbar library for {target_os}",
            lib_dir.display()
        ));
    }
    if target_os == "windows" {
        let bin = prefix.join("bin");
        let has_dll = ["libtorrent-rasterbar.dll", "torrent-rasterbar.dll"]
            .iter()
            .any(|name| bin.join(name).is_file());
        if !has_dll {
            return Err(format!(
                "{} contains neither libtorrent-rasterbar.dll nor torrent-rasterbar.dll",
                bin.display()
            ));
        }
    }
    Ok(())
}

fn resolve_override(raw: &str) -> Resolved {
    let raw_path = PathBuf::from(raw);
    let joined = if raw_path.is_absolute() {
        raw_path
    } else {
        PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR")).join(raw_path)
    };
    let prefix = fs::canonicalize(&joined).unwrap_or_else(|e| {
        fail(format!(
            "NODESTONE_LIBTORRENT_NS_PREFIX={raw:?} cannot be resolved ({}): {e}",
            joined.display()
        ))
    });
    if !prefix.is_dir() {
        fail(format!("{} is not a directory", prefix.display()));
    }

    let ns_header = prefix.join("include/libtorrent/ns_version.hpp");
    let header = read_text(&ns_header).unwrap_or_else(|e| {
        fail(format!(
            "{e}\n\
             The override is not a libtorrent-ns prefix (plain upstream libtorrent is not supported)."
        ))
    });
    let release = parse_string_define(&header, "LIBTORRENT_NS_VERSION").unwrap_or_else(|| {
        fail(format!(
            "{} does not define LIBTORRENT_NS_VERSION",
            ns_header.display()
        ))
    });
    let ns_abi = parse_int_define(&header, "LIBTORRENT_NS_ABI").unwrap_or_else(|| {
        fail(format!(
            "{} does not define a numeric LIBTORRENT_NS_ABI",
            ns_header.display()
        ))
    });
    if release != env!("CARGO_PKG_VERSION") {
        fail(format!(
            "override prefix is libtorrent-ns {release}, but libtorrent-ns-sys requires {}",
            env!("CARGO_PKG_VERSION")
        ));
    }
    if ns_abi != EXPECTED_NS_ABI {
        fail(format!(
            "override prefix has libtorrent-ns ABI {ns_abi}, expected {EXPECTED_NS_ABI}"
        ));
    }

    let upstream_header =
        read_text(&prefix.join("include/libtorrent/version.hpp")).unwrap_or_else(|e| fail(e));
    let upstream_version = parse_string_define(&upstream_header, "LIBTORRENT_VERSION")
        .map(|v| v.strip_suffix(".0").unwrap_or(&v).to_string())
        .unwrap_or_else(|| "unknown".to_string());

    let trim_level = parse_trim_stamp(&prefix).unwrap_or_else(|e| fail(e));
    let lib_dir = find_lib_dir(&prefix).unwrap_or_else(|e| fail(e));
    check_native_library(&prefix, &lib_dir).unwrap_or_else(|e| fail(e));

    let commit = fs::read_to_string(prefix.join("share/libtorrent-ns/build-info.txt"))
        .ok()
        .and_then(|text| {
            text.lines().find_map(|line| {
                let (key, value) = line.split_once('=')?;
                (key.trim() == "commit" && !value.trim().is_empty())
                    .then(|| value.trim().to_string())
            })
        })
        .unwrap_or_else(|| "unknown".to_string());

    Resolved {
        prefix,
        lib_dir,
        release,
        upstream_version,
        ns_abi,
        trim_level,
        commit,
        source: "override",
        target: env::var("TARGET").unwrap_or_else(|_| "unknown".to_string()),
    }
}

fn resolve_platform(platform: Platform) -> Resolved {
    let prefix = meta_var(platform, "prefix").unwrap_or_else(|| {
        fail(format!(
            "the selected platform crate libtorrent-ns-sys-{} did not provide its prefix; \
             ensure Cargo is building for {} and the crate was not modified",
            platform.id, platform.triple
        ))
    });
    let need = |key: &str| -> String {
        meta_var(platform, key).unwrap_or_else(|| {
            fail(format!(
                "libtorrent-ns-sys-{} did not emit metadata `{}`",
                platform.id, key
            ))
        })
    };
    let release = need("release");
    let upstream_version = need("upstream_version");
    let target = need("target");
    let commit = need("commit");
    let ns_abi: u32 = need("ns_abi")
        .parse()
        .unwrap_or_else(|_| fail("platform crate emitted a non-numeric ns_abi"));
    let trim_level: u8 = need("trim_level")
        .parse()
        .unwrap_or_else(|_| fail("platform crate emitted a non-numeric trim_level"));
    if release != env!("CARGO_PKG_VERSION") {
        fail(format!(
            "platform crate libtorrent-ns-sys-{} carries release {release}, expected {}",
            platform.id,
            env!("CARGO_PKG_VERSION")
        ));
    }
    if target != platform.triple {
        fail(format!(
            "platform crate libtorrent-ns-sys-{} carries payload for {target}, expected {}",
            platform.id, platform.triple
        ));
    }
    if ns_abi != EXPECTED_NS_ABI {
        fail(format!(
            "platform crate libtorrent-ns-sys-{} has libtorrent-ns ABI {ns_abi}, expected {EXPECTED_NS_ABI}",
            platform.id
        ));
    }
    if trim_level > 2 {
        fail(format!(
            "platform crate libtorrent-ns-sys-{} has invalid trim level {trim_level}",
            platform.id
        ));
    }
    let prefix = PathBuf::from(prefix);
    let manifest = prefix.join("share/libtorrent-ns/manifest.json");
    if !manifest.is_file() {
        fail(format!(
            "platform payload manifest {} is missing",
            manifest.display()
        ));
    }
    let lib_dir = find_lib_dir(&prefix).unwrap_or_else(|e| fail(e));
    check_native_library(&prefix, &lib_dir).unwrap_or_else(|e| fail(e));
    Resolved {
        prefix,
        lib_dir,
        release,
        upstream_version,
        ns_abi,
        trim_level,
        commit,
        source: "platform",
        target,
    }
}

fn write_meta(resolved: &Resolved) {
    let out_dir = PathBuf::from(env::var_os("OUT_DIR").expect("OUT_DIR"));
    let include_dir = resolved.prefix.join("include");
    let bin_dir = resolved.prefix.join("bin");
    let meta = format!(
        "/// Absolute path of the selected native prefix.\n\
         pub const PREFIX: &str = {:?};\n\
         /// Directory containing libtorrent-ns, Boost and OpenSSL headers.\n\
         pub const INCLUDE_DIR: &str = {:?};\n\
         /// Directory containing the libtorrent-ns link library.\n\
         pub const LIB_DIR: &str = {:?};\n\
         /// Directory containing Windows runtime DLLs, when present.\n\
         pub const BIN_DIR: &str = {:?};\n\
         /// NodeStone libtorrent-ns release, for example `2.1.3-ns.1`.\n\
         pub const RELEASE: &str = {:?};\n\
         /// Upstream libtorrent version this release is based on.\n\
         pub const UPSTREAM_VERSION: &str = {:?};\n\
         /// NodeStone-specific ABI number compiled into the native library.\n\
         pub const NS_ABI: u32 = {};\n\
         /// Compile-time trim level of the native library (0, 1 or 2).\n\
         pub const TRIM_LEVEL: u8 = {};\n\
         /// Git commit that produced the native payload, or `unknown` for an override.\n\
         pub const COMMIT: &str = {:?};\n\
         /// `platform` for a packaged payload, `override` for a local prefix.\n\
         pub const SOURCE: &str = {:?};\n\
         /// Rust target triple this resolution was requested for.\n\
         pub const TARGET: &str = {:?};\n",
        resolved.prefix.to_string_lossy(),
        include_dir.to_string_lossy(),
        resolved.lib_dir.to_string_lossy(),
        bin_dir.to_string_lossy(),
        resolved.release,
        resolved.upstream_version,
        resolved.ns_abi,
        resolved.trim_level,
        resolved.commit,
        resolved.source,
        resolved.target,
    );
    fs::write(out_dir.join("meta.rs"), meta).expect("write generated metadata");

    for key in [
        "NODESTONE_LIBTORRENT_NS_PREFIX",
        "NODESTONE_LIBTORRENT_PREFIX",
        "NODESTONE_TRIM_LEVEL",
    ] {
        println!("cargo:rerun-if-env-changed={key}");
    }
    println!(
        "cargo:rerun-if-changed={}",
        resolved
            .prefix
            .join("share/libtorrent-ns/manifest.json")
            .display()
    );
    println!(
        "cargo:rerun-if-changed={}",
        resolved
            .prefix
            .join("share/nodestone/libtorrent-trim.txt")
            .display()
    );

    println!("cargo:prefix={}", resolved.prefix.display());
    println!("cargo:include={}", include_dir.display());
    println!("cargo:lib_dir={}", resolved.lib_dir.display());
    println!("cargo:release={}", resolved.release);
    println!("cargo:upstream_version={}", resolved.upstream_version);
    println!("cargo:ns_abi={}", resolved.ns_abi);
    println!("cargo:trim_level={}", resolved.trim_level);
    println!("cargo:commit={}", resolved.commit);
    println!("cargo:target={}", resolved.target);
    println!("cargo:source={}", resolved.source);
}

fn main() {
    let override_prefix = env::var("NODESTONE_LIBTORRENT_NS_PREFIX")
        .ok()
        .filter(|v| !v.is_empty())
        .or_else(|| {
            env::var("NODESTONE_LIBTORRENT_PREFIX")
                .ok()
                .filter(|v| !v.is_empty())
        });
    if let Some(raw) = override_prefix {
        let resolved = resolve_override(&raw);
        write_meta(&resolved);
        return;
    }

    let Some(platform) = platform_for_target() else {
        fail(format!(
            "no prebuilt platform package exists for target {} (os={}, arch={}, env={})",
            env::var("TARGET").unwrap_or_else(|_| "unknown".to_string()),
            env::var("CARGO_CFG_TARGET_OS").unwrap_or_default(),
            env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default(),
            env::var("CARGO_CFG_TARGET_ENV").unwrap_or_default(),
        ));
    };
    let resolved = resolve_platform(platform);
    write_meta(&resolved);
}
