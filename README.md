# Darkline（HarmonyOS NEXT 适配版）

本仓库是 [anomalyco/darkline](https://github.com/anomalyco/darkline) 的 Fork，一款基于 Rust 和 [Rune](https://github.com/littlezhuxzz/rune) 构建的免费原生 PDF 阅读与编辑工具，支持高速渲染、多标签页、文本选择与搜索、扫描件/图片 OCR、页面编辑、批注标记、表单填写与电子签名。所有功能均同时提供命令行工具（`darkline`），方便脚本与自动化调用。

本 Fork 在保留 **HarmonyOS NEXT / OpenHarmony（arm64-v8a）** 原生适配与 HAP 工程壳（`ohos-app/`）的基础上，功能已同步至上游 **Darkline v1.9.16**（含 v1.6.0 / v1.7.0 / v1.8.x / v1.9.0 – v1.9.16 系列更新）。

## 同步的上游功能（v1.5.7 → v1.9.16）

- **直接编辑 PDF**：移动、缩放、重排、删除原有文本块与嵌入图片，直接编辑表格单元格并增删行列；`Format painter` 格式刷、样式吸管与富文本编辑。
- **技术图纸与审阅**：图纸比例校准，长度/周长/面积/计数测量与 CSV 工程量导出；可排序批注列表、可保存工具栏预设、版本对比叠加（Compare）与保留批注的页面替换（Replace pages）。
- **阅读与导航**：侧边栏拖动调整宽度、内部链接悬停预览卡片（可缩放/平移）、页面网格切换、平滑滚动与“关闭最后一个标签时退出”设置、最近文件单项移除。
- **签名与批注增强**：记住上次签名、粘贴剪贴板签名图片、签名/印章放置实时预览、绘图八向手柄缩放、文本标记端点拖拽、工具栏高亮改色、`Show hidden text` 检查。
- **OCR、工具与导出**：`All tools` 总览、OCR 命令面板别名、`Recognize all pages` / `Save searchable PDF` 进度与取消、静默打印与全部标签打印；Word / Excel / Markdown / JSON 导出与签名验证修复。
- **性能与渲染**：内容流/解压/CPU 光栅化加速、按需解码与可见区域 JPEG 2000、GPU/瓦片缓存优化、PDF 解析与文本查找加固；扫描仪状态轮询防饿死与 macOS AirScan 会话加固；XLSX/DOCX 表格合并单元格、财务小计与欧洲千分位小数解析修复。
- **外观与页面主题**：桌面/Web/iOS/Android 统一支持 System / Light / Dark 应用外观，以及 Follow app / Original / Sepia / Sage / Dark / Custom 页面主题（含对比度检查与一键优化）；深色页面默认保留图片原色并适配 1-bit 模板、Type 3 字形与黑白扫描件；支持按标签页覆盖页面外观。
- **v1.8.1 → v1.9.3 更新**：新增 CSC API v2 云端签名与可选 EU Trusted List（EUTL）QES 验证、证书签名详情预览与设置中的 Signatures 页；OpenCode 首次连接引导（示例提示词/Copy prompt/Open OpenCode）与“Ask OpenCode about this PDF”及选中文本入口；大纲全部展开/折叠与方向键导航设置；分离的 Highlight / Underline / Strike-through 工具、OCR 完成提示中的 Save searchable PDF、JPEG EXIF 方向支持、渲染缓存上限与空闲内存回收，以及表格导出、OCR 行序与 eIDAS 证书 EKU 等修复。
- **v1.9.4 → v1.9.16 更新**：补齐桌面端、Web、iOS 与 Android 的可访问性缺口；macOS 版为 Mac App Store 沙盒做准备（安全书签、功能门控与打包元数据）；证书签名新增不可用证书列表与可选的 non-document EKU 签名及设置开关；文本标记工具独立分组并合并拆分按钮；新增原生内置格式插件接缝与只读闸门；另含文档装载、渲染与滚动、输入法与编辑、文案本地化等多项修复与性能优化。

## HarmonyOS 适配说明

- **Rust 依赖**：`[patch."https://github.com/anomalyco/rune"]` 指向 [littlezhuxzz/rune](https://github.com/littlezhuxzz/rune) 的统一 OHOS 分支提交 `b97dae4d`（以上游 `d93f5599` 为基础，合并 Darkline OHOS C ABI 适配层与模拟器 CPU 渲染回退，以及 opencode 相机/屏幕/网络/运行时权限桥接与 RuneCord 语音/SIP 界面），保留 OHOS 窗口/渲染表面、IME、输入法/输入事件、剪贴板、文件选择器、深链、系统字体等支持。
- **应用入口**：`apps/ohos` 提供 `libdarkline_ohos.so`（产物名 `librune_app.so`），与 `ohos-app/` 中的 ArkTS/C++ NAPI 桥接（XComponent + Vulkan `VK_OHOS_surface`、IME、文件/URI、打印、OCR、剪贴板、触控/鼠标/键盘/手写笔）协同运行。
- **平台适配**：系统 OCR（CoreVisionKit）、系统打印、文件持久化与原子写入回退、系统字体回退扫描、媒体/外链、证书签名、本地 Agent 与 OpenCode 的 OHOS 行为适配均已保留，并排除了桌面 Linux 的 D-Bus/X11/Wayland 依赖。
- **HAP 壳工程（`ohos-app/`）**：包含触摸惯性滚动、手写笔压感、多窗口、文件选择器、打印、系统 OCR 等桥接代码与资源。仓库不包含签名证书与密码，请按下方说明配置本机调试签名。
- **模拟器 CPU 回退**：模拟器的 Vulkan express 层无法为离屏图像绑定显存，检测到设备型号为 `emulator` 时自动设置 `READER_GPU=0` 并通过 Rune 的 CPU 渲染器（`cpu-boot`）绘制界面与页面；真机保持 Vulkan 渲染路径不变。

## 目录说明

- `apps/desktop`：跨平台桌面端应用（`reader-desktop`）
- `apps/cli`：命令行工具（`darkline`）
- `apps/ohos`：HarmonyOS NEXT 原生共享库 crate（`librune_app.so`）
- `ohos-app/`：HarmonyOS NEXT HAP 工程（DevEco Studio / `devecocli` / `hvigorw` 构建）
- `crates/`：核心 PDF 渲染、OCR、签名、国际化、Rune 视图等组件

## 构建与运行

### 1. 桌面端与 CLI

Rust 工具链版本由 `rust-toolchain.toml` 指定（1.99.1），建议使用 `rustup` 管理的 `cargo`。在 Linux 上链接需要安装 `libxkbcommon-dev`（X11 运行时需 `libxkbcommon-x11-0`）。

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

### 2. HarmonyOS NEXT（真机 arm64-v8a / 模拟器 x86_64）

1. 安装 HarmonyOS SDK（API 26）、Rust 1.99.1 及 `aarch64-unknown-linux-ohos` 目标，并准备 OHOS NDK `clang` / `llvm-ar` 链接器。
2. 按本机环境配置交叉编译（示例：Linux/WSL 使用 HarmonyOS SDK 的 NDK）：

```sh
export CC_aarch64_unknown_linux_ohos="$NDK/llvm/bin/clang"
export CXX_aarch64_unknown_linux_ohos="$NDK/llvm/bin/clang++"
export AR_aarch64_unknown_linux_ohos="$NDK/llvm/bin/llvm-ar"
export CFLAGS_aarch64_unknown_linux_ohos="--sysroot=$NDK/sysroot"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_OHOS_LINKER="$NDK/llvm/bin/clang"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_OHOS_RUSTFLAGS="-C link-arg=--sysroot=$NDK/sysroot -C link-arg=-fuse-ld=lld"
```

3. 编译原生库并放置到 `ohos-app/entry/libs/arm64-v8a/librune_app.so`；如需在 x86_64 模拟器上运行，再按同样方式编译并放置 `ohos-app/entry/libs/x86_64/librune_app.so`：

```sh
cargo build --release --target aarch64-unknown-linux-ohos -p darkline-ohos
mkdir -p ohos-app/entry/libs/arm64-v8a
cp target/aarch64-unknown-linux-ohos/release/librune_app.so ohos-app/entry/libs/arm64-v8a/librune_app.so

# 仅模拟器需要
cargo build --release --target x86_64-unknown-linux-ohos -p darkline-ohos
mkdir -p ohos-app/entry/libs/x86_64
cp target/x86_64-unknown-linux-ohos/release/librune_app.so ohos-app/entry/libs/x86_64/librune_app.so
```

4. 配置签名并构建、安装 HAP：

```sh
cd ohos-app
devecocli signature generate --product default   # 或使用 DevEco Studio 配置调试签名
devecocli build --modules entry
devecocli run --skip-build --device <serial>
```

> 注意：`.cargo/config.toml` 中的 `linker` 默认保留为 HarmonyOS 本机构建路径；跨平台构建时请使用环境变量覆盖。

## 上游与许可

- 原始上游项目：[anomalyco/darkline](https://github.com/anomalyco/darkline)
- 底层 UI 引擎 Fork：[littlezhuxzz/rune](https://github.com/littlezhuxzz/rune)
- 本项目采用 [Apache License 2.0](LICENSE-APACHE) 或 [MIT License](LICENSE-MIT) 双协议授权，可任选其一。
