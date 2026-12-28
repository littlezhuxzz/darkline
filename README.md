# Darkline（HarmonyOS NEXT 适配版）

本仓库是 [anomalyco/darkline](https://github.com/anomalyco/darkline) 的 Fork，一款基于 Rust 和 [Rune](https://github.com/littlezhuxzz/rune) 构建的免费原生 PDF 阅读与编辑工具，支持高速渲染、多标签页、文本选择与搜索、扫描件/图片 OCR、页面编辑、批注标记、表单填写与电子签名。所有功能均同时提供命令行工具（`darkline`），方便脚本与自动化调用。

本 Fork 重点新增了 **HarmonyOS NEXT / OpenHarmony（arm64-v8a）** 原生应用适配，并包含了运行鸿蒙应用所需的 HAP 工程壳（`ohos-app/`）。

## 本 Fork 主要改动

- **HarmonyOS NEXT 适配**：
  - 新增 `apps/ohos` Rust 动态库入口 crate，对接鸿蒙宿主窗口与渲染表面。
  - 新增 `crates/ocr/src/ohos.rs` 与 `apps/desktop/src/print/ohos.rs`，桥接鸿蒙系统 OCR 与打印能力。
  - 适配桌面端文件读写、系统字体、媒体后端、外链打开、证书签名、批注编辑与本地 Agent（包括 OpenCode）交互。
  - 更新 `crates/i18n/locales/` 中的中英文与繁体中文本地化文案。
- **HAP 壳工程（`ohos-app/`）**：包含 ArkTS 入口、输入法/文件/OCR 原生桥接代码（`entry/src/main/cpp`、`entry/src/main/ets`）、资源文件与 Hvigor 构建配置（已移除本机签名证书与密码，使用前请在 DevEco Studio 中重新配置签名）。
- **依赖切换**：根目录 `Cargo.toml` 中的 `[patch."https://github.com/anomalyco/rune"]` 已统一指向本人的 Rune Fork：[littlezhuxzz/rune](https://github.com/littlezhuxzz/rune)。

## 目录说明

- `apps/desktop`：跨平台桌面端应用（`reader-desktop`）
- `apps/cli`：命令行工具（`darkline`）
- `apps/ohos`：HarmonyOS NEXT 原生共享库 crate（`libdarkline_ohos.so` / `librune_app.so`）
- `ohos-app/`：HarmonyOS NEXT HAP 工程（使用 DevEco Studio 或 `hvigorw` 构建打包）
- `crates/`：核心 PDF 渲染、OCR、签名、国际化、Rune 视图等组件

## 构建与运行

### 1. 桌面端与 CLI

Rust 工具链版本由 `rust-toolchain.toml` 指定，建议使用 `rustup` 管理的 `cargo`。在 Linux 上链接需要安装 `libxkbcommon-dev`（X11 运行时需 `libxkbcommon-x11-0`）。

```sh
cargo build --release
scripts/fetch-corpus.sh   # 可选：下载测试 PDF 到 corpus/
```

使用 [Nix](https://nixos.org)（flakes）构建：

```sh
nix build         # 构建桌面端与 CLI
nix build .#cli   # 仅构建 CLI
nix develop       # 进入开发环境
```

运行示例：

```sh
target/release/reader-desktop file.pdf other.pdf   # 启动桌面端；READER_GPU=0 强制 CPU 渲染
target/release/darkline info file.pdf --json       # 查看 PDF 信息；darkline --help 查看全部命令
target/release/darkline sign file.pdf --cert signer.p12 --password-stdin -o signed.pdf
target/release/darkline verify signed.pdf --json   # 基于本地系统根证书校验签名
```

### 2. HarmonyOS NEXT（arm64-v8a）

1. 确保已安装 HarmonyOS SDK（API 26）与对应的 `aarch64-unknown-linux-ohos` Rust 目标及 `clang` 链接器。
2. 如 `.cargo/config.toml` 中的 `linker` 路径与本机环境不同，请按本机实际 `clang` 路径修改。
3. 编译原生库并将生成的 `.so` 放置到 `ohos-app/entry/libs/arm64-v8a/librune_app.so`：

```sh
cargo build --release --target aarch64-unknown-linux-ohos -p darkline-ohos
```

4. 使用 DevEco Studio 打开 `ohos-app/`（或在配置好签名后执行 `hvigorw assembleHap`）：
   - 在 `ohos-app/build-profile.json5` 或 DevEco Studio 的 **File → Project Structure → Signing Configs** 中配置你自己的调试/发布签名。
   - 构建并安装 HAP 到 HarmonyOS NEXT 设备或模拟器即可运行。

## 上游与许可

- 原始上游项目：[anomalyco/darkline](https://github.com/anomalyco/darkline)
- 底层 UI 引擎 Fork：[littlezhuxzz/rune](https://github.com/littlezhuxzz/rune)
- 本项目采用 [Apache License 2.0](LICENSE-APACHE) 或 [MIT License](LICENSE-MIT) 双协议授权，可任选其一。
