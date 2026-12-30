<div align="center">

# PicoHandEnhance

**为 PICO 4 / PICO 4 Pro 与 PICO Neo 3 带来原生 Hexagon HTA 加速的 Quest 2 v2.10.0 热切换手部追踪、可选 Quest 风格捏合菜单手势，以及系统级 OpenXR 多模态与标准手部追踪扩展支持。**

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/PICO%204%20%2F%20Neo%203-PICO%20OS%205.13.7-orange.svg)](#环境要求)
[![Releases](https://img.shields.io/github/v/release/WolalaQAQ/PicoHandEnhance)](https://github.com/WolalaQAQ/PicoHandEnhance/releases)
[![PicoEnhance](https://img.shields.io/badge/Suite-PicoEnhance-0A24FF.svg)](https://wolalaqaq.github.io/PicoEnhance/)

[English](README.md) | **简体中文**

[主要功能](#主要功能) · [安装指南](#安装指南) · [配套应用](#配套应用) · [从源码构建](#从源码构建) · [卸载与回滚](#卸载与回滚)

</div>

---

**PicoHandEnhance** 是面向 **PICO 4 / PICO 4 Pro**（社区反馈亦兼容 **PICO Neo 3**；`PICO OS 5.13.7`，Magisk，SELinux Enforcing）的手部追踪增强模块。它通过双引擎路由库在骁龙 XR2 Gen 1 的 Hexagon Tensor Accelerator（HTA）上原生运行 Quest 2 v2.10.0（`DETV62 + DPEV30MG + MGV30MG`）手追流水线，同时保留随时热切回 PICO 原厂手追的能力。

本仓库与 GitHub Releases **仅分发纯开源代码与开源构建产物**，不包含任何 Meta 模型、Quest 固件文件、PICO 系统库或签名私钥。PICO 原厂 `libHandTracking.so` 会在刷入 Magisk 模块时从你的头显本机自动备份，Quest 2 运行时资产则由你在本地运行 `prepare_assets.py` 从自备固件源提取并注入模块。通过 Magisk 挂载系统库属于系统级修改，请自行评估风险；禁用或卸载模块后重启即可完全恢复原厂状态。

## 主要功能

- **原生 Hexagon HTA 运行 Quest 2 v2.10.0 手追**：在头显的高通 HTA 上执行 `DETV62` 手部检测与 `DPEV30MG`（`_image_encoder` + `_fusion`），在 CPU 上执行 `MGV30MG` 微手势推理，完整对接 PICO `pvrtrackingservice` ABI 与 `HandDetectToSlam` 共享内存。
- **双引擎实时热切换与系统菜单手势模式**：无需重启即可在 Quest 2 与 PICO 原厂手追之间 1 帧热切，支持在线调节检测间隔（`1–6` 帧）、双引擎通用的系统菜单手势模式（**PICO 原厂**默认、**Quest 捏合**防握拳误触且保留非惯用手应用内 `MENU_PRESSED`、或**禁用**），以及重置在线标定与重试后端初始化。
- **系统级 OpenXR 多模态与标准手部扩展层**：通过 Magisk 挂载 64/32 位 `libopenxr_forwardloader.so`，向 OpenXR 应用暴露 `XR_META_simultaneous_hands_and_controllers`（支持握柄防鬼手抑制距离调节）、`XR_FB_hand_tracking_aim`（v2）、`XR_FB_hand_tracking_mesh`（v3，运行时从头显本机 `XRShell.apk` 解析手部网格）、`XR_EXT_hand_tracking_data_source`（v1）与 `XR_META_hand_tracking_microgestures`（v1）；底层运行时原生支持的扩展自动透明直通。
- **免 Root 中英双语配套应用（`com.pico.handenhance`）**：零 Android 权限、零 `su`/子进程执行、零联网权限，随系统语言自动切换简体中文/英文，并内置 90 Hz OpenXR VR 实时测试界面，用于直接核对网格、射线、四指捏合、微手势与多模态追踪。应用仅通过应用沙盒内的文件邮箱与模块自带的 `pico_hand_panel` 守护进程通信，后者强制校验包 UID、目录 inode 及编译期固化的 APK 签名证书 SHA-256。

## 环境要求

| 项目 | 要求 |
| --- | --- |
| **头显** | PICO 4 Pro / PICO 4（`A8110`，Snapdragon XR2 Gen 1；不含 PICO 4 Ultra）；PICO Neo 3（`A7H10`，Snapdragon XR2 Gen 1，社区实测可用） |
| **系统固件** | PICO OS 5.13.7（Android 10 / API 29，`arm64-v8a`） |
| **Root** | Magisk v20.4+（支持 SELinux Enforcing） |
| **资产准备环境（PC）** | Python 3.10+、`numpy`、已连接 PICO 头显的 ADB |
| **Quest 2 固件源** | 完整版 Quest 2（`hollywood`）v2.10.0 OTA 构建号 `52371960014500150`（用户自备） |

刷入脚本在安装前会自动校验 Android SDK 29、`arm64-v8a`、必要 PICO 系统库、受支持机型（`A8110` / `A7H10`）与 `5.13.7` 系统版本，避免误刷到不兼容设备或固件。

## 安装指南

### 1. 下载开源发布文件

前往 [Releases](https://github.com/WolalaQAQ/PicoHandEnhance/releases) 下载：
- `PicoHandEnhance-base-v<version>.zip` — 基础 Magisk 模块（**请勿直接刷入 `-base-` 包**，需先在第 3 步注入 Quest 资产）
- `PicoHandEnhance-v<version>.apk` — 免 Root 配套应用
- `prepare_assets.py`（或直接使用本仓库的 `scripts/prepare_assets.py`）

在电脑端安装 `numpy`（无需 PyTorch）：

```bash
pip install numpy
```

### 2. 准备 Quest 2 固件来源

`prepare_assets.py` 会提取**完整版** Quest 2（`hollywood`）构建号 `52371960014500150` 中的 7 个手追运行时文件，并在打包前逐一校验 SHA-256。任选以下一种来源自行传入即可：

- **完整版 OTA 直链（`--quest-url`，最省流量）**：可自行前往第三方社区固件归档站（如 [cocaine.trade](https://cocaine.trade/)，与本项目无隶属关系）查找 Quest 2（`hollywood`）完整 OTA 构建号 `52371960014500150`，复制其 `.zip` 直链填入 `--quest-url`。脚本通过 HTTP Range 只拉取 `odm` 分区中手追文件所在的少量 ext4 数据块（实际约 11 MB，无需下载完整 1.1 GB）。若站点不支持 Range 或需要浏览器人机校验，可先在浏览器下载 ZIP 后改用 `--quest-ota`。
- **本地完整版 OTA ZIP（`--quest-ota`）**：指向电脑本地已下载的 Quest 2 完整 OTA ZIP，脚本按需读取，无需整包解压镜像。
- **本地已解压目录（`--quest-dir`）**：指向从自有 Quest 2 提取的 `odm/` 或 `etc/handtracking/runtime/` 目录。

### 3. 提取资产并合成可刷入的 Magisk ZIP

通过 ADB 连接你的 PICO 头显（仅用于一次性读取 `/vendor/lib64/libhta_hexagon_runtime.so` 的 HTA Op 表，不会在本地保留该系统库），然后运行下面任意一条单行命令（Windows PowerShell、CMD、macOS 与 Linux 通用）：

```bash
# 方式 A：填入自备 Quest 2 完整 OTA 直链，按需 HTTP Range 提取
python prepare_assets.py --quest-url "<你自行获取的 Quest 2 52371960014500150 完整 OTA 直链>" --base-zip PicoHandEnhance-base-v1.1.0.zip

# 方式 B：从本地 Quest 2 完整 OTA ZIP 惰性提取
python prepare_assets.py --quest-ota "/path/to/quest2_hollywood_52371960014500150.zip" --base-zip PicoHandEnhance-base-v1.1.0.zip

# 方式 C：从本地已解压的 Quest 2 手追运行时目录打包
python prepare_assets.py --quest-dir "/path/to/etc/handtracking/runtime" --base-zip PicoHandEnhance-base-v1.1.0.zip
```

执行完成后会在基础包同目录生成 `PicoHandEnhance-v1.1.0-ready.zip`（可用 `--out-zip` 指定输出路径）。若本地已有从 PICO 头显拉取的 `libhta_hexagon_runtime.so`，也可附加 `--pico-hta-so "/path/to/libhta_hexagon_runtime.so"` 完全离线运行。

### 4. 刷入模块并安装配套应用

1. 将生成的成品 ZIP 推送到头显并安装配套应用：
   ```bash
   adb push PicoHandEnhance-v1.1.0-ready.zip /sdcard/Download/
   adb install -r PicoHandEnhance-v1.1.0.apk
   ```
2. 在头显中打开 **Magisk** → **模块 → 从本地安装**，选择 `/sdcard/Download/PicoHandEnhance-v1.1.0-ready.zip`。刷入时 `customize.sh` 会自动将你本机原厂 `/system/lib64/libHandTracking.so` 备份为模块内的 `libHandTracking_orig.so`。
3. **重启头显一次**，使 Magisk 挂载 `libHandTracking.so` 与 64/32 位 `libopenxr_forwardloader.so`。
4. 确认已在 PICO 系统设置中开启**手部追踪**。

## 配套应用

在头显应用列表中打开 **PicoHandEnhance**（自动跟随系统简中/英文）即可：
- 实时查看追踪服务状态、当前生效引擎、原厂库备份状态与 OpenXR 扩展层挂载状态。
- 一键 1 帧热切换 **Quest 2** 与 **PICO 原厂** 手部追踪，无需重启追踪服务。
- 调节检测频率（`1–6` 帧，默认每 `3` 帧；30 Hz 手柄模式自动上限 `2`）。
- 切换**系统菜单手势**模式（即时生效，Quest 2 与 PICO 原厂引擎通用）：**PICO 原厂**（默认）、**Quest 捏合**（惯用手掌心朝内开手食指短捏打开系统菜单、长捏重置视角；非惯用手保留应用内 `MENU_PRESSED`；双手握拳均不误触）或**禁用**（关闭双手掌心系统手势信号）。
- 开关系统级 OpenXR 多模态扩展（`XR_META_simultaneous_hands_and_controllers`）、握柄防鬼手抑制及抑制距离（`10` / `13` / `16` / `20` cm；下次启动 OpenXR 应用生效）。
- 开关标准 OpenXR 手部扩展（`XR_FB_hand_tracking_aim`、`XR_FB_hand_tracking_mesh`、`XR_EXT_hand_tracking_data_source`、`XR_META_hand_tracking_microgestures`），设置**惯用手**（自动（右）/ 右手 / 左手，同时控制 AIM `DOMINANT_HAND`/`MENU_PRESSED` 与 **Quest 捏合**系统菜单归属），并启动内置 90 Hz VR 手势与扩展实时测试界面。
- 重置在线时序/手尺标定、重试后端加载或重启追踪服务。

## 从源码构建

跨平台构建脚本 `scripts/build.py` 针对 Android API 29 编译全部原生目标（通过纯空壳 ABI Stub 链接 `libtianti_shm_dynamic.so`），执行严格的 ELF/ABI 校验与宿主机单元测试（`mm_layer_test`、`menu_gesture_gate_test` 与 `quest_mg30_test`），通过环境变量安全传入签名密钥（不出现在命令行或日志中），并将签名证书 SHA-256 自动编入 `pico_hand_panel`，最终打包出纯开源基础 Magisk ZIP。

构建依赖：Android NDK `26.1.10909125`、Android SDK Platform `android-35` 与 Build-Tools `35.0.0`、JDK 17+、Python 3.10+。

```bash
# 本地开发构建（在 build/ 下自动生成临时测试 keystore）
python scripts/build.py --allow-ephemeral-keystore --test-host

# 使用自有持久化 keystore 的正式构建（务必成对安装同一构建生成的 APK 与模块 ZIP）
# 请通过 PHE_KEYSTORE_PASS 与 PHE_KEY_PASS 环境变量传入密码，不要使用命令行参数传入
export PHE_KEYSTORE_PASS="<STORE_PASS>"
export PHE_KEY_PASS="<KEY_PASS>"
python scripts/build.py --keystore /path/to/release.keystore --key-alias "<KEY_ALIAS>" --test-host

# 运行仓库边界校验与单元测试
python scripts/check_repo.py --base-zip build/release/PicoHandEnhance-base-v1.1.0.zip
python -m unittest discover -s tests -p "test_*.py" -v
```

### GitHub Actions 自动发布配置

推送与 `magisk/module.prop`、`app/AndroidManifest.xml` 及双语 `CHANGELOG` 版本一致的 `vX.Y.Z` tag 时，`.github/workflows/release.yml` 会自动构建并发布 GitHub Release。正式发版前请在仓库 Settings → Secrets and variables → Actions 中配置：
- `PHE_KEYSTORE_BASE64`：Base64 编码的 PKCS12/JKS 签名 keystore
- `PHE_KEYSTORE_PASS`：keystore 密码
- `PHE_KEY_ALIAS`：签名密钥别名
- `PHE_KEY_PASS`：密钥密码（与 `PHE_KEYSTORE_PASS` 相同时可省略）

## 卸载与回滚

1. 在 Magisk Manager 中禁用或卸载 **PicoHandEnhance** 模块并重启头显。
2. 如不再需要，卸载配套应用 `com.pico.handenhance`。

**ADB 紧急回滚**（若头显画面异常无法操作 Magisk）：

```bash
adb shell "su -c 'touch /data/adb/modules/pico_hand_enhance/disable && reboot'"
```

所有系统库覆盖均通过 Magisk 挂载实现，禁用或卸载模块并重启后即可完整恢复 PICO 原厂手追与 OpenXR 运行时。

## 贡献者

- [@Deadofnothing](https://github.com/Deadofnothing) — PICO Neo 3（`A7H10`）实测与兼容支持（PR #1）
- [@YukinoStuki2](https://github.com/YukinoStuki2) — 手追会话暂停提示修复（PR #3）
- [@SekiDesu01](https://github.com/SekiDesu01) — Quest 风格捏合菜单手势提议与实测（Issue #4）

## 开源协议

[MIT](LICENSE)

---

属于 **[PicoEnhance](https://wolalaqaq.github.io/PicoEnhance/)** 开源增强套件（[GitHub](https://github.com/WolalaQAQ/PicoEnhance)）。
