# Changelog

## [1.1.0] - 2026-12-30

### Features
- **Standard OpenXR hand-tracking extensions (`libopenxr_forwardloader.so`, 64-bit & 32-bit)**: Added system-wide support for `XR_FB_hand_tracking_aim` (v2, including aim rays, four-finger pinch strength, `DOMINANT_HAND`, and `MENU_PRESSED`), `XR_FB_hand_tracking_mesh` (v3, parsed at runtime from the headset's own `XRShell.apk`), `XR_EXT_hand_tracking_data_source` (v1), and `XR_META_hand_tracking_microgestures` (v1). Extensions natively provided by an underlying runtime continue to pass straight through.
- **Working `MGV30MG` microgestures and neural pinch (`libHandTracking.so`)**: Fixed double `in_zp` (`195`) subtraction on BoltNN pre-baked `int32` bias convolutions in `quest_mg30.h` that previously saturated block 0 outputs and suppressed `MGV30MG` probabilities, aligned discrete microgesture triggering with Quest 2's single-frame `> 0.3333` peak gate (with release hysteresis and cooldown), and bridged Quest microgesture events to the OpenXR layer over runtime sysprop. This activates all five microgestures (`swipe_left`, `swipe_right`, `swipe_forward`, `swipe_backward`, `tap_thumb`) and restores neural `PinchStart`/`PinchEnd` assistance for occluded pinches.
- **3-mode engine-agnostic system menu gesture (`libHandTracking.so`, `pico_hand_panel`, companion app)**: Added a live switch between **Stock PICO** (default), **Quest Pinch** (dominant-hand palm-facing open index pinch opens the system menu or recenters on hold, fists are ignored, and the non-dominant hand keeps in-app `MENU_PRESSED`), and **Off**, working identically across both the Quest 2 and Stock PICO engines. Thanks to [@SekiDesu01](https://github.com/SekiDesu01) for proposing and testing this feature in Issue #4.
- **Companion app controls and 90 Hz VR live tester (`com.pico.handenhance`)**: Added toggles for standard OpenXR hand extensions, **Dominant Hand** selection (`Auto (Right)` / `Right` / `Left`, controlling both AIM and Quest Pinch assignment), and a built-in 90 Hz OpenXR VR tester (`HandTestActivity`) for inspecting hand meshes, aim rays, four-finger pinch strength, microgestures, and simultaneous hand-and-controller tracking. Also fixed the inactive hand-tracking hint so paused tracking sessions no longer assume the system toggle is off (PR #3, thanks to [@YukinoStuki2](https://github.com/YukinoStuki2)).

### Design Rationale
- **Runtime `XRShell.apk` mesh extraction**: `XR_FB_hand_tracking_mesh` reads the hand skeleton and mesh geometry directly from the headset's installed `XRShell.apk` at runtime rather than shipping proprietary mesh assets in the repository or release archive.
- **Shared menu-gesture gate above both engines**: Running the 3-mode menu-gesture state machine at the router output gives consistent **Stock PICO / Quest Pinch / Off** behavior regardless of whether Quest 2 or Stock PICO tracking is active, while keeping palm-facing system gesture suppression synchronized with AIM `MENU_PRESSED` in the OpenXR layer.
- **BoltNN pre-baked convolution bias alignment**: Hexagon `OP_Caffe2_QuantizedConv2d_8x8to8` stores `b_i32 = b_true - in_zp * sum(w - w_zp)`. Multiplying raw `uint8` activations directly preserves the exact Quest 2 `MGV30MG` numerics without modifying `quest_dpe30_cpu.qbin`.

### Notes & Caveats
- **Upgrade instructions**: Because `libHandTracking.so`, 64/32-bit `libopenxr_forwardloader.so`, `pico_hand_panel`, and `PicoHandEnhance-v1.1.0.apk` all changed, re-run `prepare_assets.py` against `PicoHandEnhance-base-v1.1.0.zip` (using the same Quest 2 `52371960014500150` source), flash the resulting `PicoHandEnhance-v1.1.0-ready.zip`, install `PicoHandEnhance-v1.1.0.apk`, and reboot once. Always install the APK and Magisk ZIP from the same build so certificate pinning matches.
- **Verified scope**: Verified on **PICO 4 Pro** (`A8110`, `PICO OS 5.13.7`, Magisk, SELinux Enforcing) with Quest 2 `hollywood` build `52371960014500150` assets. Microgestures (`XR_META_hand_tracking_microgestures`) are backed by Quest 2 `MGV30MG` and are active when the Quest engine is selected; **PICO Neo 3** (`A7H10`) remains community-tested.

## [1.0.1] - 2026-12-05

### Changes
- **PICO Neo 3 (`A7H10`) installer & tooling support on PICO OS `5.13.7`**: Updated `magisk/customize.sh` to allow `A7H10` alongside `A8110` while keeping the strict `PICO OS 5.13.7` firmware check (`A8110` continues to verify the exact stock `libHandTracking.so` SHA-256; `A7H10` uses the fail-closed ELF + size + non-wrapper verification path).
- **Multi-device ADB auto-selection**: Updated `scripts/prepare_assets.py` (and unit tests) to recognize `A7H10` / `PICOA7H10` in addition to `A8110` / `PICOA8110`.
- **Documentation**: Updated English and Simplified Chinese READMEs to reflect compatibility with **PICO 4 / PICO 4 Pro** (`A8110`, excluding PICO 4 Ultra) and community-tested **PICO Neo 3** (`A7H10`) on `PICO OS 5.13.7`. Thanks to [@Deadofnothing](https://github.com/Deadofnothing) for testing and PR #1.

### Notes
- No changes to the native hand-tracking runtime, OpenXR multimodal layer, or companion app logic compared to `v1.0.0`. Existing **PICO 4 Pro** users on `v1.0.0` do not need to re-flash.

## [1.0.0] - 2026-12-02

### Features
- **Hot-switchable dual-engine hand tracking (`libHandTracking.so`)**: Runs Quest 2 v2.10.0 (`DETV62` + `DPEV30MG` on Qualcomm Hexagon HTA + `MGV30MG` causal TCN on CPU) natively on PICO 4 Pro (`PICO OS 5.13.7`), with instant runtime hot-switching back and forth to stock PICO hand tracking (`libHandTracking_orig.so`) and configurable detection cadence (`det_interval`).
- **System-wide OpenXR multimodal layer (`libopenxr_forwardloader.so`, 64-bit & 32-bit)**: Exposes `XR_META_simultaneous_hands_and_controllers` on top of PICO's OpenXR runtime with configurable held-hand suppression distance and transparent passthrough when a runtime natively provides the extension.
- **Rootless companion app (`com.pico.handenhance`) & privileged mailbox daemon (`pico_hand_panel`)**: Zero-permission companion APK communicating over an app-sandbox `QHS1` file mailbox verified by UID, inode, and compile-time pinned signing certificate SHA-256.
- **Zero-binary open-source distribution & local asset preparation (`scripts/prepare_assets.py`)**: Pure-Python + NumPy extractor (no PyTorch dependency) supporting local extracted directories, local Quest 2 OTA ZIPs, and user-supplied HTTP Range URLs, plus automatic Magisk `customize.sh` backup of stock `libHandTracking.so` on device.

### Design Rationale
- **Compile-time ABI stub for `libtianti_shm_dynamic.so`**: Keeps the repository and GitHub Releases free of any proprietary PICO libraries while linking against the exact `waterdrop::NamedSharedMemoryHolder` ABI exported on device.
- **Pure-Python lazy ext4 + OTA reader**: Reads only the handful of compressed `odm` blocks containing the 7 Quest 2 handtracking files rather than unpacking a full multi-gigabyte OTA archive.
- **Compile-time certificate pinning**: `scripts/build.py` extracts the signing certificate SHA-256 from whichever keystore signs the companion APK and compiles it directly into `pico_hand_panel`, preserving strict authentication for both official releases and self-built forks.

### Notes & Caveats
- Verified on **PICO 4 Pro** running **PICO OS 5.13.7** (Magisk, SELinux Enforcing) with Quest 2 `hollywood` build `52371960014500150` assets.
- The base Magisk ZIP published on GitHub Releases intentionally omits proprietary Meta/PICO binaries; run `scripts/prepare_assets.py` to inject your locally obtained Quest 2 runtime assets before flashing.
