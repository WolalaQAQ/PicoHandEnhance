# 更新日志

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
