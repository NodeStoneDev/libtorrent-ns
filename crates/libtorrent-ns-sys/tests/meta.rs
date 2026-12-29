use std::path::Path;

use libtorrent_ns_sys::*;

#[test]
fn metadata_describes_the_packaged_release() {
    assert_eq!(RELEASE, env!("CARGO_PKG_VERSION"));
    assert_eq!(UPSTREAM_VERSION, "2.1.3");
    assert_eq!(NS_ABI, 1);
    assert_eq!(TRIM_LEVEL, 0);
    assert!(matches!(SOURCE, "platform" | "override"));
    assert!(Path::new(PREFIX).is_dir(), "missing prefix {}", PREFIX);
    assert!(Path::new(INCLUDE_DIR)
        .join("libtorrent/ns_version.hpp")
        .is_file());
    assert!(Path::new(INCLUDE_DIR).join("boost/version.hpp").is_file());
    assert!(Path::new(INCLUDE_DIR).join("openssl/ssl.h").is_file());
    assert!(Path::new(LIB_DIR).is_dir());
    if SOURCE == "platform" {
        assert_eq!(COMMIT.len(), 40);
        assert!(COMMIT.bytes().all(|byte| byte.is_ascii_hexdigit()));
    }
}

#[test]
fn metadata_target_matches_the_selected_platform() {
    #[cfg(all(target_os = "linux", target_arch = "x86_64", target_env = "gnu"))]
    assert_eq!(TARGET, "x86_64-unknown-linux-gnu");
    #[cfg(all(target_os = "linux", target_arch = "aarch64", target_env = "gnu"))]
    assert_eq!(TARGET, "aarch64-unknown-linux-gnu");
    #[cfg(all(target_os = "windows", target_arch = "x86_64", target_env = "gnu"))]
    assert_eq!(TARGET, "x86_64-pc-windows-gnu");
    #[cfg(all(target_os = "windows", target_arch = "aarch64", target_env = "gnu"))]
    assert_eq!(TARGET, "aarch64-pc-windows-gnullvm");
    #[cfg(all(target_os = "macos", target_arch = "x86_64"))]
    assert_eq!(TARGET, "x86_64-apple-darwin");
    #[cfg(all(target_os = "macos", target_arch = "aarch64"))]
    assert_eq!(TARGET, "aarch64-apple-darwin");
}
