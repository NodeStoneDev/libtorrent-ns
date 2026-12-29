# libtorrent-ns-sys-windows-arm64

这是面向 `aarch64-pc-windows-gnullvm`（Windows aarch64 (gnullvm)）的原生负载包，由带标签的 libtorrent-ns
发布构建生成。

本 crate 是 [`libtorrent-ns-sys`](https://crates.io/crates/libtorrent-ns-sys)
的实现细节。请依赖主 crate，不要直接选择平台 crate；所有平台 crate 会与
`libtorrent-ns-sys` 同版本发布。

本 crate 不提供 Rust FFI 绑定。`native/` 目录包含完整、自包含的原生前缀：
libtorrent-ns、Boost 和 OpenSSL 头文件，libtorrent-ns 动态库（以及 Windows
所需运行时 DLL）、许可证和 `share/libtorrent-ns/manifest.json`。
