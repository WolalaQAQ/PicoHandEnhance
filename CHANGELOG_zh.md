# 更新日志

## [1.1.0] - 2026-12-30

### Features
- **系统级标准 OpenXR 手部追踪扩展（64/32 位 `libopenxr_forwardloader.so`）**：新增 `XR_FB_hand_tracking_aim`（v2，提供射线、四指捏合强度、`DOMINANT_HAND` 与 `MENU_PRESSED`）、`XR_FB_hand_tracking_mesh`（v3，运行时从头显本机 `XRShell.apk` 解析手部网格）、`XR_EXT_hand_tracking_data_source`（v1）与 `XR_META_hand_tracking_microgestures`（v1）。底层运行时已原生提供的扩展继续透明直通。
- **修复并启用 `MGV30MG` 微手势与神经捏合（`libHandTracking.so`）**：修复 `quest_mg30.h` 对 BoltNN 预烘焙 `int32` 偏置卷积重复减去 `in_zp`（`195`）导致首层饱和、概率长期归零的问题；将微手势离散触发逻辑对齐 Quest 2 原生单帧 `> 0.3333` 峰值门限（配合释放迟滞与冷却），并通过运行时 sysprop 桥接到 OpenXR 扩展层。五项微手势（`swipe_left`、`swipe_right`、`swipe_forward`、`swipe_backward`、`tap_thumb`）与遮挡场景的神经 `PinchStart`/`PinchEnd` 辅助均已恢复工作。
- **双引擎通用三模式系统菜单手势（`libHandTracking.so`、`pico_hand_panel`、配套应用）**：支持实时切换 **PICO 原厂**（默认）、**Quest 捏合**（惯用手掌心朝内开手食指短捏打开系统菜单、长捏重置视角，双手握拳不误触，非惯用手保留应用内 `MENU_PRESSED`）与 **禁用**，在 Quest 2 与 PICO 原厂手追引擎下行为一致。感谢 [@SekiDesu01](https://github.com/SekiDesu01) 在 Issue #4 中的提议与实测反馈。
- **配套应用扩展控制与 90 Hz VR 实时测试器（`com.pico.handenhance`）**：新增标准 OpenXR 手部扩展总开关、**惯用手**选择（自动（右）/ 右手 / 左手，同时决定 AIM 与 Quest 捏合归属）以及内置 90 Hz OpenXR VR 实时测试界面（`HandTestActivity`），可直接查看手部网格、射线、四指捏合、微手势与手追手柄同屏状态。同时修正手追会话暂停时误报系统总开关未开启的提示（PR #3，感谢 [@YukinoStuki2](https://github.com/YukinoStuki2)）。

### Design Rationale
- **运行时从 `XRShell.apk` 解析手部网格**：`XR_FB_hand_tracking_mesh` 在头显端实时读取本机 `XRShell.apk` 中的手部网格与骨骼绑定数据，避免在开源仓库或 Release 中附带任何专有网格资产。
- **路由层统一托管菜单手势状态机**：将三模式菜单手势门控放在双引擎输出之后，使 Quest 2 与 PICO 原厂引擎共享同一套 **PICO 原厂 / Quest 捏合 / 禁用** 交互，并与 OpenXR 层的 AIM `MENU_PRESSED` 保持状态一致。
- **对齐 BoltNN 预烘焙卷积偏置约定**：Hexagon `OP_Caffe2_QuantizedConv2d_8x8to8` 的 `b_i32` 已包含 `-in_zp * sum(w - w_zp)`，直接以原始 `uint8` 激活参与乘加即可与 Quest 2 `MGV30MG` 数值比特级一致，无需改动 `quest_dpe30_cpu.qbin`。

### Notes & Caveats
- **升级说明**：本版本更新了 `libHandTracking.so`、64/32 位 `libopenxr_forwardloader.so`、`pico_hand_panel` 与 `PicoHandEnhance-v1.1.0.apk`。从 `v1.0.0` / `v1.0.1` 升级时，请用 `prepare_assets.py` 重新基于 `PicoHandEnhance-base-v1.1.0.zip`（继续使用同一个 Quest 2 `52371960014500150` 固件源）生成 `PicoHandEnhance-v1.1.0-ready.zip` 并刷入，同时安装配套的 `PicoHandEnhance-v1.1.0.apk` 后重启一次。请确保 APK 与模块 ZIP 来自同一版本构建，以匹配证书指纹校验。
- **已验证范围**：已在 **PICO 4 Pro**（`A8110`，`PICO OS 5.13.7`，Magisk，SELinux Enforcing）及 Quest 2 `hollywood` 构建号 `52371960014500150` 资产上验证。微手势（`XR_META_hand_tracking_microgestures`）由 Quest 2 `MGV30MG` 提供，仅在启用 Quest 引擎时触发；**PICO Neo 3**（`A7H10`）仍以社区反馈兼容为准。

## [1.0.1] - 2026-12-05

### 变更内容
- **安装脚本放行 PICO Neo 3（`A7H10`，限定 `PICO OS 5.13.7`）**：更新 `magisk/customize.sh`，在保持严格 `PICO OS 5.13.7` 系统版本校验的前提下同时放行 `A8110` 与 `A7H10`（`A8110` 继续校验原厂 `libHandTracking.so` 精确 SHA-256，`A7H10` 走 fail-closed ELF + 体积 + 非 wrapper 校验路径）。
- **多设备 ADB 自动识别**：更新 `scripts/prepare_assets.py` 及单元测试，支持自动识别 `A7H10` / `PICOA7H10` 与 `A8110` / `PICOA8110`。
- **双语文档同步**：更新中英文 README，补充 **PICO 4 / PICO 4 Pro**（`A8110`，不含 PICO 4 Ultra）与社区实测 **PICO Neo 3**（`A7H10`）在 `PICO OS 5.13.7` 上的兼容说明。感谢 [@Deadofnothing](https://github.com/Deadofnothing) 的测试与 PR #1。

### 说明
- 原生手追引擎、OpenXR 多模态层及配套应用核心逻辑相对 `v1.0.0` 无变更，已在 **PICO 4 Pro** 上使用 `v1.0.0` 的用户无需重刷。

## [1.0.0] - 2026-12-02

### Features
- **双引擎热切换手部追踪（`libHandTracking.so`）**：在 PICO 4 Pro（`PICO OS 5.13.7`）上原生运行 Quest 2 v2.10.0 手追流水线（高通 Hexagon HTA 跑 `DETV62` + `DPEV30MG`，CPU 跑 `MGV30MG` 因果 TCN），支持运行期在 Quest 与 PICO 原厂手追（`libHandTracking_orig.so`）之间实时热切换，并可调节检测间隔（`det_interval`）。
- **系统级 OpenXR 多模态扩展层（64/32 位 `libopenxr_forwardloader.so`）**：在 PICO 原生 OpenXR 运行时之上提供标准 `XR_META_simultaneous_hands_and_controllers` 扩展，支持可调握柄抑制距离；若底层运行时已原生支持该扩展则自动透明直通。
- **免 Root 配套应用（`com.pico.handenhance`）与特权邮箱守护进程（`pico_hand_panel`）**：配套 APK 零权限、零 `su`/子进程执行，通过应用沙盒内的 `QHS1` 文件邮箱通信；守护进程校验 UID、inode 与编译期固化的签名证书 SHA-256。
- **零专有二进制开源发布与本地资产提取工具（`scripts/prepare_assets.py`）**：纯 Python + NumPy（无需 PyTorch），支持本地解压目录、本地 Quest 2 OTA ZIP 与用户自填 HTTP Range 直链按需提取；刷入 Magisk 模块时由 `customize.sh` 自动从本机备份原厂 `libHandTracking.so`。

### Design Rationale
- **`libtianti_shm_dynamic.so` 编译期空壳 Stub**：仅声明运行期所需的 5 个 `waterdrop::NamedSharedMemoryHolder` 符号供编译链接，确保公开仓库与 Release 不含任何 PICO 系统库。
- **纯 Python 惰性 OTA + ext4 读取**：直接按需读取 `odm` 分区中包含手追资产的少量压缩块，无需整包解出数 GB 镜像。
- **编译期证书指纹绑定**：`scripts/build.py` 自动读取签名所用 keystore 的证书 SHA-256 并编入 `pico_hand_panel`，既保证官方 Release 签名强校验，也让自行编译的分支直接匹配自签密钥。

### Notes & Caveats
- 已在 **PICO 4 Pro**、**PICO OS 5.13.7**（Magisk，SELinux Enforcing）与 Quest 2 `hollywood` 构建号 `52371960014500150` 资产上验证。
- GitHub Release 分发的基础 Magisk ZIP 不含任何 Meta 或 PICO 专有二进制，刷入前需先在电脑端运行 `scripts/prepare_assets.py` 将自备 Quest 2 资产注入基础包。
