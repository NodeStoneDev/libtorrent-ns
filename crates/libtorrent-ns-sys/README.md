# libtorrent-ns-sys

`libtorrent-ns-sys` 提供 NodeStone `libtorrent-ns` 2.1.3-ns.3 的预编译原生库、完整头文件、
许可证和 Cargo 构建元数据。本 crate 不包含 Rust FFI 绑定，也不在编译时运行 C/C++ 编译器。

## 支持的平台

| 平台 | Rust target | 负载 crate |
| --- | --- | --- |
| Linux x86_64（glibc） | `x86_64-unknown-linux-gnu` | `libtorrent-ns-sys-linux-x64` |
| Linux aarch64（glibc） | `aarch64-unknown-linux-gnu` | `libtorrent-ns-sys-linux-arm64` |
| macOS x86_64 | `x86_64-apple-darwin` | `libtorrent-ns-sys-macos-x64` |
| macOS arm64 | `aarch64-apple-darwin` | `libtorrent-ns-sys-macos-arm64` |
| Windows x86_64（GNU） | `x86_64-pc-windows-gnu` | `libtorrent-ns-sys-windows-x64` |
| Windows x86_64（MSVC） | `x86_64-pc-windows-msvc` | `libtorrent-ns-sys-windows-x64-msvc` |
| Windows arm64（gnullvm） | `aarch64-pc-windows-gnullvm` | `libtorrent-ns-sys-windows-arm64` |

Windows x64 同时支持 GNU 与 MSVC 环境（Windows arm64 为 gnullvm）。其余 target
会在构建脚本中报错，而不是提供一个无法链接的载荷。MSVC 负载的导入库为
`torrent-rasterbar.lib`、动态库为 `torrent-rasterbar.dll`，`bin/` 还带有
app-local 的 Visual C++ CRT 运行时 DLL；GNU 负载沿用 `libtorrent-rasterbar` 命名。

## 使用

将主 crate 放入普通 `[dependencies]`，让 Cargo 自动选择对应平台 crate，并在下游
`build.rs` 中读取 Cargo 注入的 `DEP_LIBTORRENT_NS_SYS_*` 元数据。Cargo 只向依赖了
`links` crate 的包的构建脚本导出 `DEP_*`；放进 `[build-dependencies]` 不会得到这些变量。

```toml
[dependencies]
libtorrent-ns-sys = "=2.1.3-ns.3"
```

```rust
fn main() {
    let prefix = std::env::var("DEP_LIBTORRENT_NS_SYS_PREFIX").unwrap();
    let include = std::env::var("DEP_LIBTORRENT_NS_SYS_INCLUDE").unwrap();
    let lib_dir = std::env::var("DEP_LIBTORRENT_NS_SYS_LIB_DIR").unwrap();
    let release = std::env::var("DEP_LIBTORRENT_NS_SYS_RELEASE").unwrap();
    println!("cargo:rerun-if-env-changed=DEP_LIBTORRENT_NS_SYS_PREFIX");
    // Use prefix/include, prefix/lib (and prefix/bin on Windows) with cc/CMake/build scripts.
}
```

可用的元数据键为 `PREFIX`、`INCLUDE`、`LIB_DIR`、`RELEASE`、`UPSTREAM_VERSION`、`NS_ABI`、
`TRIM_LEVEL`、`COMMIT`、`SOURCE` 和 `TARGET`。父 crate 的 Rust 常量使用 `INCLUDE_DIR`、
`BIN_DIR` 等名称，与构建脚本的 `DEP_*` 键并不完全相同；下游构建脚本应读取上文列出的
`DEP_*` 环境变量（没有 `DEP_LIBTORRENT_NS_SYS_INCLUDE_DIR` 或 `..._BIN_DIR`）。Windows 原生库依赖
`bin/` 中的运行时 DLL；使用动态库的程序或测试需要把该目录加入运行时搜索路径。

## C/C++ 编译宏

使用本 crate 的头文件编译 C++ 时，必须定义与预编译原生库一致的 libtorrent 配置宏：
`TORRENT_ABI_VERSION=2`、`TORRENT_USE_OPENSSL`、`TORRENT_SSL_PEERS`、
`TORRENT_USE_LIBCRYPTO` 和 `TORRENT_USE_RTC=0`。缺少这些宏会使头文件布局或内联实现与
动态库不一致，部分配置下还会直接触发编译错误。例如 `g++` 至少需要：

```bash
g++ -std=c++17 -I"$PREFIX/include" -L"$PREFIX/lib" \
  -DTORRENT_ABI_VERSION=2 -DTORRENT_USE_OPENSSL -DTORRENT_SSL_PEERS \
  -DTORRENT_USE_LIBCRYPTO -DTORRENT_USE_RTC=0 \
  your_source.cpp -ltorrent-rasterbar
```

MSVC 下对应命令（在开发者命令提示符中执行，链接导入库
`torrent-rasterbar.lib`，并确保 `%PREFIX%\bin` 在 `PATH` 中）：

```bat
cl /nologo /std:c++17 /EHsc /I"%PREFIX%\include" ^
  /DTORRENT_ABI_VERSION=2 /DTORRENT_USE_OPENSSL /DTORRENT_SSL_PEERS ^
  /DTORRENT_USE_LIBCRYPTO /DTORRENT_USE_RTC=0 ^
  your_source.cpp /link /LIBPATH:"%PREFIX%\lib" torrent-rasterbar.lib
```

## 原生负载

每个平台 crate 的 `native/` 目录是完整前缀，包含：

- `include/libtorrent`、`include/boost`、`include/openssl` 头文件；
- `lib/` 下的 libtorrent-ns 动态库（Windows 为导入库，动态库位于 `bin/`）；
- `licenses/` 或 `share/licenses/` 下的许可证文本；
- `share/libtorrent-ns/manifest.json` 与 `build-info.txt`，记录版本、commit、ABI、trim
  级别和每个文件的 SHA-256。

所有平台使用同一版本 `2.1.3-ns.2`，上游版本为 libtorrent `2.1.3`。`trim_level` 固定为 `0`，
即不裁剪 libtorrent-ns 公共 API。OpenSSL `3.6.2` 静态链接进 libtorrent-ns 动态库，Boost
`1.92.0` 只提供头文件。

## 覆盖与本地开发

父 crate 支持通过环境变量覆盖原生前缀，便于在打包前或 SDK 联合开发时使用本地构建结果。
设置 `NODESTONE_LIBTORRENT_NS_PREFIX`（旧名 `NODESTONE_LIBTORRENT_PREFIX` 仍被接受）指向
已安装的 libtorrent-ns 前缀。覆盖模式仍会校验头文件、版本和 trim 标记。构建、打包与发布
流程见仓库中的 `crates/README.md`。

## 许可证

本 crate 的 Rust 与构建脚本代码采用 BSD-3-Clause。原生负载同时包含 BSD-3-Clause 的
libtorrent-ns、BSL-1.0 的 Boost 头文件和 Apache-2.0 的 OpenSSL；具体文本随各平台 crate
分发，发布资产中还提供 `sbom.cdx.json`。
