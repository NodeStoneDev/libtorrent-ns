//! Build metadata for the prebuilt `libtorrent-ns` native distribution.
//!
//! This crate has no Rust FFI bindings. It selects one
//! `libtorrent-ns-sys-<target>` payload crate, validates it, and exposes its
//! include/library directories together with the NS release identity.
//!
//! Downstream build scripts should read the Cargo metadata emitted by this
//! crate (`DEP_LIBTORRENT_NS_SYS_PREFIX`, `..._RELEASE`, `..._NS_ABI`,
//! `..._TRIM_LEVEL`, `..._UPSTREAM_VERSION`, `..._TARGET`, `..._COMMIT` and
//! `..._SOURCE`) rather than parsing these Rust constants.

include!(concat!(env!("OUT_DIR"), "/meta.rs"));
