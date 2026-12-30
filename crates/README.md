# libtorrent-ns-sys 维护与发布

本目录是 `libtorrent-ns-sys` Cargo workspace。主 crate `libtorrent-ns-sys` 通过
target 依赖选择一个 `libtorrent-ns-sys-<target>` 平台 crate；平台 crate 内含
`native/` 原生前缀，不包含 Rust FFI 代码。七个平台模板由
`crates/tools/gen_platform_crates.py` 生成，修改模板或版本时请同步重新生成并运行
`cargo fmt`：

```bash
python3 crates/tools/gen_platform_crates.py
cargo fmt --manifest-path crates/Cargo.toml --all
```

## 版本规则

当前发布版本为 `2.1.3-ns.3`。一次发版需要同时更新以下位置：

- `crates/Cargo.toml` 的 `workspace.package.version`；
- `crates/libtorrent-ns-sys/Cargo.toml` 中七个平台的 `version` 约束；
- `include/libtorrent/ns_version.hpp` 的 `LIBTORRENT_NS_VERSION`；
- `src/version.cpp` 中实现若使用了字面版本；
- Git tag `ns-v<版本>`（例如 `ns-v2.1.3-ns.3`）。该 tag 前缀不会触发上游
  libtorrent 的 `v*` 发布工作流。

`meta` CI job 会校验 tag、workspace 版本和 `ns_version.hpp` 是否一致。

## 原生构建

所有构建都由 `scripts/sys` 下的脚本完成，CI 与本地使用同一套脚本。

### 依赖输入

- Boost `1.92.0` 头文件：`scripts/sys/prepare-boost.sh <输出目录> [缓存目录]` 从 GitHub
  Release 下载并校验固定 SHA-256，只解出头文件和 `LICENSE_1_0.txt`。
- OpenSSL `3.6.2`：`scripts/sys/fetch-openssl.sh <源码目录>` 下载并校验固定源码包。
  `scripts/sys/build-openssl-minimal.sh <target> <源码> <构建目录> <安装前缀>` 构建
  最小静态 OpenSSL（`no-shared`、`no-apps` 等），设置 `OPENSSL_CC` 可指定编译器。
- libtorrent-ns：`scripts/sys/build-libtorrent.sh` 读取 `SYS_WORK`、`SYS_PREFIX`、
  `BOOST_INCLUDE`、`OPENSSL_PREFIX`、可选的 `TOOLCHAIN_PREFIX`、`SYS_CC`、`SYS_CXX` 和
  `SYS_CXX_FLAGS`。固定使用 Ninja、`MinSizeRel`、共享 libtorrent 和 trim level `0`，
  禁用上游测试、示例、工具、Python 绑定与 webtorrent；保留 deprecated-functions 以匹配 ABI 2。
  checkout 必须先初始化 `deps/try_signal` 子模块。

### 打包一个平台

`scripts/sys/ci-build-platform.sh` 是 CI 入口，读取 job 提供的环境变量，依次完成
OpenSSL 与 libtorrent 构建、平台库名修正、Boost 头文件闭包收集、前缀打包、C++ smoke
和平台 crate 打包。本地复现时可按 `.github/workflows/sys-release.yml` 中对应 matrix
设置这些变量，或在已验证的原生前缀上直接调用：

```bash
python3 scripts/sys/collect-boost-headers.py \
  --boost-include <boost根目录> --lt-include <前缀>/include \
  --openssl-include <前缀>/include --cxx g++ --out <裁剪后的boost目录>
python3 scripts/sys/pack-prefix.py \
  --prefix <libtorrent-ns前缀> --boost-include <裁剪后的boost目录> \
  --openssl-include <前缀>/include \
  --boost-license <boost根目录>/LICENSE_1_0.txt \
  --openssl-license <OpenSSL源码>/LICENSE.txt \
  --target windows-x64 --release 2.1.3-ns.3 \
  --commit "$(git rev-parse HEAD)" --out crates/platforms/windows-x64
CXX=g++ bash scripts/sys/smoke-native.sh crates/platforms/windows-x64/native
```

`collect-boost-headers.py` 用目标平台编译器预处理已安装的 libtorrent 头文件，并复制
编译器实际打开的 Boost 头文件；smoke 会编译并运行一个同时引用 libtorrent 与
`ns_version.hpp` 的 C++17 程序，验证头文件闭包、链接库、运行时加载路径和 NS ABI。
Linux 打包前会用 `patchelf --set-soname` 固定 SONAME，macOS 用 `install_name_tool`
设置 `@rpath/libtorrent-rasterbar.dylib`。Windows GNU/gnullvm 用
`collect-windows-runtime.sh` 递归复制工具链中确实被导入的运行时 DLL；MSVC 构建
（`CXX=cl`、`HOST_OS=windows`、`OPENSSL_TARGET=VC-WIN64A`、`MAKE=nmake`）由
同一脚本复制 Visual C++ CRT 运行时 DLL。`pack-prefix.py` 同时接受 MSVC 的
`torrent-rasterbar.lib` / `torrent-rasterbar.dll` 命名。

`pack-prefix.py` 输出 `native/include`、`native/lib`、`native/bin`（Windows）、许可证、
`native/share/libtorrent-ns/build-info.txt` 与带逐文件 SHA-256 的 `manifest.json`。
原生负载不提交到 Git，由 `.gitignore` 排除。
GitHub artifact 传输不保留 Unix 执行位，因此 `canonicalize-crates.py` 与
`publish-crates.py` 在重新打包前显式把 Linux/macOS 动态库设为 `0755`，
`make-release-assets.py` 也在 tarball 中写入 `0755`；`verify-platform-crate.py`
会校验 `.so`/`.dylib` 的用户执行位。

## CI 工作流

`.github/workflows/sys-release.yml` 的 job：

1. `meta`：解析 `ns-v*` tag（或手动输入的发布 tag），校验版本；
2. `boost`：由 Ubuntu runner 下载并上传固定 Boost 头文件 artifact；
3. `build`、`build-windows-msvc` 与 `build-macos`：Linux x64/arm64（Ubuntu）、
   Windows x64（UCRT64 GNU）、Windows x64（MSVC，windows-2022 + Visual Studio）、
   Windows arm64（CLANGARM64 gnullvm）和 macOS x64 在对应平台原生构建；macOS arm64
   在 Intel runner 上交叉编译，smoke 完成 arm64 链接与 Mach-O 检查后执行
   `cargo package` 生成平台 `.crate`；
4. `package`：下载七个原生目录和七个平台 `.crate`，用
   `canonicalize-crates.py` 统一归档字节，逐个验证 manifest 哈希，运行父 crate
   测试，再用 `package-parent.py` 生成父 `.crate`，最后由
   `make-release-assets.py` 生成原生 tarball、SBOM 与 `SHA256SUMS`；
5. `github-release`：仅在 tag 推送时运行，创建/更新 GitHub Release 并上传
   `sys-dist` 的全部资产；
6. `publish-crates`：仅在 tag 推送且仓库变量 `LIBTORRENT_NS_SYS_OIDC_READY` 为
   `true` 时运行，使用 `rust-lang/crates-io-auth-action@v1` 换取短期 token。

`workflow_dispatch` 只执行前四个 job 的构建与打包，不创建 GitHub Release，也不发布
crates.io。tag 推送时即使 `publish-crates` 被跳过，`github-release` 仍会产出完整资产。

### 为什么需要本地临时 registry

父 crate 的依赖是七个平台 crate 的精确版本；首次准备父 `.crate` 时它们还不在
crates.io。Cargo 即使使用 `--no-verify` 也会解析这些版本依赖。因此
`package-parent.py` 在本机启动一个临时 sparse registry，把本次工作区中已打好的
七个平台 `.crate` 作为 index 内容，并通过 Cargo `source.crates-io.replace-with`
让父 crate 成功打包；生成的父 `.crate` 仍然只声明 crates.io 版本依赖，不引用临时
registry 地址。Cargo 在把已提取的 `.crate` 重新打包时还会再规范化一次
`Cargo.toml.orig`，所以 `canonicalize-crates.py` 与 `package-parent.py` 各做一次
规范化；规范化后的归档再次打包字节保持稳定，因此 release 中的 `.crate` 与随后
`cargo publish` 上传并由 crates.io 记录的 checksum 一致。

## 首次发布与 OIDC 启用

1. 提交代码并推送 `ns-v2.1.3-ns.3` tag。等待所有构建、`package`、`github-release`
   job 成功；`publish-crates` 会在 OIDC 变量未开启时跳过。
2. 在 crates.io 生成一次性发布 token。下载该次 workflow run 的 `sys-dist` artifact，
   解压后在仓库根目录运行：

   ```bash
   CARGO_REGISTRY_TOKEN=<一次性token> \
     python3 scripts/sys/publish-crates.py ns-v2.1.3-ns.3 <解压目录>
   ```

   脚本按七个平台 → 父 crate 的顺序发布；已存在的版本必须 checksum 一致才会跳过，
   否则失败。随后 crates.io API 的 checksum 会与 release artifact 比对。
3. 在 crates.io 为全部八个 crate 配置 Trusted Publishing：GitHub 仓库
   `NodeStoneDev/libtorrent-ns`，工作流文件名 `sys-release.yml`（如平台要求环境，
   再补充对应 environment 配置）。
4. 在 GitHub 仓库新建 Actions repository variable
   `LIBTORRENT_NS_SYS_OIDC_READY = true`，重跑该 run 的 `publish-crates` job（或在下
   一次 tag 发布时由工作流自动运行）。脚本会检查八个版本均已存在且 checksum 匹配，
   不重复上传。

后续版本只需推 `ns-v*` tag；`publish-crates` 在 OIDC 已开启后自动执行。

## 产物命名

- `libtorrent-ns-sys-<版本>-<平台>.tar.gz`：七个原生前缀，解压到目录即可得到
  `include/`、`lib/` 等结构；
- `libtorrent-ns-sys-<版本>.crate` 与 `libtorrent-ns-sys-<平台>-<版本>.crate`：八个
  crates.io 包；
- `sbom.cdx.json`：CycloneDX 1.5 SBOM，列出 libtorrent-ns、libtorrent、Boost、
  OpenSSL 及各平台 tarball 哈希；
- `SHA256SUMS`：以上全部资产的 SHA-256。

发布前可在本地对 stage 产物运行
`verify-platform-crate.py <crate> --name <name> --version <version>` 检查平台 crate
的 native manifest 与逐文件哈希。注意本仓库只发布 `libtorrent-ns-sys` 系列；
NodeStoneSDK 及其 `nodestone-engine` 的消费迁移由 SDK 仓库单独完成。
