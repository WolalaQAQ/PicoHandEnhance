<div align="center">

# PicoHandEnhance

**Quest 2 v2.10.0 HTA hand tracking (hot-switchable), optional Quest-style pinch menu gestures, and system-wide OpenXR multimodal & standard hand-tracking extensions for PICO 4 / PICO 4 Pro and PICO Neo 3.**

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/PICO%204%20%2F%20Neo%203-PICO%20OS%205.13.7-orange.svg)](#requirements)
[![Releases](https://img.shields.io/github/v/release/WolalaQAQ/PicoHandEnhance)](https://github.com/WolalaQAQ/PicoHandEnhance/releases)
[![PicoEnhance](https://img.shields.io/badge/Suite-PicoEnhance-0A24FF.svg)](https://wolalaqaq.github.io/PicoEnhance/)

**English** | [简体中文](README_zh.md)

[Features](#features) · [Installation](#installation) · [Companion App](#companion-app) · [Building from Source](#building-from-source) · [Uninstall & Rollback](#uninstall--rollback)

</div>

---

**PicoHandEnhance** replaces the hand-tracking runtime on **PICO 4 / PICO 4 Pro** (with community-reported support on **PICO Neo 3**; `PICO OS 5.13.7`, Magisk, SELinux Enforcing) with a dual-engine router that runs the Quest 2 v2.10.0 (`DETV62 + DPEV30MG + MGV30MG`) pipeline natively on the Snapdragon XR2 Gen 1 Hexagon Tensor Accelerator (HTA), while letting you hot-switch back to stock PICO hand tracking at any time.

This repository and its GitHub Releases distribute **open-source code and open-source binaries only**. No Meta models, Quest firmware files, PICO system libraries, or private signing keys are included. Stock PICO `libHandTracking.so` is backed up locally from your headset during Magisk installation, and Quest 2 runtime assets are extracted locally by `prepare_assets.py` from a firmware source you supply. Modifying system libraries with Magisk is done at your own risk; uninstalling or disabling the module restores stock behavior on the next boot.

## Features

- **Native Hexagon HTA Quest 2 v2.10.0 pipeline**: Runs `DETV62` (hand detection) and `DPEV30MG` (`_image_encoder` + `_fusion`) on the headset's Qualcomm HTA alongside `MGV30MG` microgesture inference on CPU, wired directly into PICO's `pvrtrackingservice` ABI and `HandDetectToSlam` shared memory.
- **Live dual-engine hot-switching & system menu gesture modes**: Switch between the Quest engine and stock PICO hand tracking without rebooting, tune detection cadence (`1–6` frames), choose between **Stock PICO** (default), **Quest Pinch** (dominant-hand palm-facing open index pinch opens the menu or recenters on hold while fists are ignored and the non-dominant hand keeps in-app `MENU_PRESSED`), or **Off** across both engines, reset online calibration, or retry backend initialization on the fly.
- **System-wide OpenXR multimodal & standard hand-tracking extensions**: Replaces 64-bit and 32-bit `libopenxr_forwardloader.so` via Magisk to expose `XR_META_simultaneous_hands_and_controllers` (with configurable held-controller hand suppression distance), `XR_FB_hand_tracking_aim` (v2), `XR_FB_hand_tracking_mesh` (v3, parsed at runtime from the headset's own `XRShell.apk`), `XR_EXT_hand_tracking_data_source` (v1), and `XR_META_hand_tracking_microgestures` (v1). Extensions natively supported by an underlying runtime pass straight through.
- **Rootless bilingual companion app (`com.pico.handenhance`)**: Zero Android permissions, zero `su` execution, and zero network access, localized in English and Simplified Chinese, with a built-in 90 Hz OpenXR VR tester for verifying mesh, aim, pinch, microgestures, and simultaneous tracking live. It communicates with the module-owned `pico_hand_panel` daemon strictly through an app-sandbox file mailbox authenticated by package UID, inode, and compile-time pinned APK certificate SHA-256.

## Requirements

| Item | Requirement |
| --- | --- |
| **Headset** | PICO 4 Pro / PICO 4 (`A8110`, Snapdragon XR2 Gen 1; excludes PICO 4 Ultra); PICO Neo 3 (`A7H10`, Snapdragon XR2 Gen 1, community-tested) |
| **Firmware** | PICO OS 5.13.7 (Android 10 / API 29, `arm64-v8a`) |
| **Root** | Magisk v20.4+ (SELinux Enforcing supported) |
| **PC for asset prep** | Python 3.10+, `numpy`, and ADB connected to your PICO headset |
| **Quest 2 firmware** | Full Quest 2 (`hollywood`) v2.10.0 OTA build `52371960014500150` (user-supplied) |

The Magisk installer verifies Android SDK 29, `arm64-v8a`, required PICO libraries, headset model (`A8110` / `A7H10`), and PICO OS `5.13.7` before installing.

## Installation

### 1. Download the open-source release files

From [Releases](https://github.com/WolalaQAQ/PicoHandEnhance/releases), download:
- `PicoHandEnhance-base-v<version>.zip` — base Magisk module (**do not flash this base ZIP directly**; inject Quest assets in Step 3 first)
- `PicoHandEnhance-v<version>.apk` — rootless companion app
- `prepare_assets.py` (or use `scripts/prepare_assets.py` from this repository)

Install `numpy` on your PC (PyTorch is not required):

```bash
pip install numpy
```

### 2. Choose your Quest 2 firmware source

`prepare_assets.py` extracts the 7 required hand-tracking files from **full** Quest 2 (`hollywood`) build `52371960014500150` and verifies all 7 SHA-256 checksums before packing. Supply whichever source you have:

- **Direct full OTA URL (`--quest-url`)**: Many users obtain Quest 2 full OTA archives from an unaffiliated community archive such as [cocaine.trade](https://cocaine.trade/) (find Quest 2 `hollywood` full OTA build `52371960014500150` and copy the direct `.zip` URL). `prepare_assets.py` uses HTTP Range requests to fetch only the required `odm` ext4 blocks (~11 MB instead of the full 1.1 GB ZIP). If a host blocks Range requests or requires browser verification, download the ZIP in your browser and use `--quest-ota`.
- **Local full OTA ZIP (`--quest-ota`)**: Point directly to your downloaded Quest 2 full OTA ZIP file; `prepare_assets.py` reads the needed blocks lazily without unpacking the full image to disk.
- **Local extracted directory (`--quest-dir`)**: Point to an `odm/` or `etc/handtracking/runtime/` directory pulled from your own Quest 2.

### 3. Prepare the ready-to-flash Magisk ZIP

Connect your headset over ADB (used once to read the HTA opcode table from `/vendor/lib64/libhta_hexagon_runtime.so` without storing it), then run one of the single-line commands below (works in Windows PowerShell, Command Prompt, macOS, and Linux):

```bash
# Option A: Stream only needed blocks from a user-supplied full OTA URL
python prepare_assets.py --quest-url "<YOUR_QUEST2_52371960014500150_ZIP_URL>" --base-zip PicoHandEnhance-base-v1.1.0.zip

# Option B: Read lazily from a local full OTA ZIP
python prepare_assets.py --quest-ota "/path/to/quest2_hollywood_52371960014500150.zip" --base-zip PicoHandEnhance-base-v1.1.0.zip

# Option C: Pack from an extracted Quest 2 runtime directory
python prepare_assets.py --quest-dir "/path/to/etc/handtracking/runtime" --base-zip PicoHandEnhance-base-v1.1.0.zip
```

This creates `PicoHandEnhance-v1.1.0-ready.zip` next to the base ZIP (override with `--out-zip`). If you already pulled `/vendor/lib64/libhta_hexagon_runtime.so` locally, add `--pico-hta-so "/path/to/libhta_hexagon_runtime.so"` to run completely offline.

### 4. Flash the module and install the companion app

1. Push the prepared ZIP to your headset and install the companion app:
   ```bash
   adb push PicoHandEnhance-v1.1.0-ready.zip /sdcard/Download/
   adb install -r PicoHandEnhance-v1.1.0.apk
   ```
2. Open **Magisk** on your PICO headset, tap **Modules → Install from storage**, and select `/sdcard/Download/PicoHandEnhance-v1.1.0-ready.zip`. During installation, `customize.sh` automatically backs up your headset's genuine stock `/system/lib64/libHandTracking.so` to `libHandTracking_orig.so`.
3. **Reboot the headset once** so Magisk mounts `libHandTracking.so` and 64/32-bit `libopenxr_forwardloader.so` cleanly.
4. Make sure **Hand Tracking** is enabled in PICO OS Settings.

## Companion App

Open **PicoHandEnhance** in the headset launcher (automatically follows English or Simplified Chinese system language) to:
- View live tracking service status, active engine, stock backup status, and OpenXR layer mount state.
- Hot-switch between **Quest 2** and **Stock PICO** hand tracking in 1 frame without restarting tracking.
- Adjust detection cadence (`1` to `6` frames; default `3`, automatically capped at `2` in 30 Hz controller mode).
- Switch **System Menu Gesture** between **Stock PICO** (default), **Quest Pinch** (dominant-hand palm-facing open index pinch opens the system menu or recenters on hold; non-dominant hand keeps in-app `MENU_PRESSED`; fists do nothing), and **Off** (disables palm system-gesture triggers on both hands). Applies live to both Quest 2 and Stock PICO engines.
- Toggle system-wide OpenXR multimodal support (`XR_META_simultaneous_hands_and_controllers`), held-controller ghost-hand suppression, and suppression radius (`10` / `13` / `16` / `20` cm; applies on next OpenXR app launch).
- Toggle standard OpenXR hand extensions (`XR_FB_hand_tracking_aim`, `XR_FB_hand_tracking_mesh`, `XR_EXT_hand_tracking_data_source`, `XR_META_hand_tracking_microgestures`), set **Dominant Hand** (`Auto (Right)` / `Right` / `Left`, controlling both AIM `DOMINANT_HAND`/`MENU_PRESSED` and which hand triggers **Quest Pinch**), and launch the built-in 90 Hz VR hand & extension tester.
- Reset online hand-scale/timing calibration, retry backend loading, or restart the tracking service.

## Building from Source

`scripts/build.py` compiles all native targets against Android API 29 (using a clean-room compile-time ABI stub for `libtianti_shm_dynamic.so`), runs strict ELF/ABI checks and host unit tests (`mm_layer_test`, `menu_gesture_gate_test`, and `quest_mg30_test`), signs `PicoHandEnhance.apk` without exposing secrets in process arguments or logs, compiles the signing certificate SHA-256 into `pico_hand_panel`, and packs the open-source base Magisk ZIP.

Prerequisites: Android NDK `26.1.10909125`, Android SDK Platform `android-35` + Build-Tools `35.0.0`, JDK 17+, and Python 3.10+.

```bash
# Local development build (generates an ephemeral keystore under build/)
python scripts/build.py --allow-ephemeral-keystore --test-host

# Production build with your own persistent keystore (always install matching APK + ZIP from the same build)
# Pass signing passwords via PHE_KEYSTORE_PASS and PHE_KEY_PASS environment variables instead of CLI args
export PHE_KEYSTORE_PASS="<STORE_PASS>"
export PHE_KEY_PASS="<KEY_PASS>"
python scripts/build.py --keystore /path/to/release.keystore --key-alias "<KEY_ALIAS>" --test-host

# Verify repository boundaries and unit tests
python scripts/check_repo.py --base-zip build/release/PicoHandEnhance-base-v1.1.0.zip
python -m unittest discover -s tests -p "test_*.py" -v
```

### GitHub Actions Release Secrets

Pushing a tag `vX.Y.Z` matching `magisk/module.prop`, `app/AndroidManifest.xml`, and both changelogs triggers `.github/workflows/release.yml`. Configure these repository secrets before publishing a signed tag:
- `PHE_KEYSTORE_BASE64`: Base64-encoded PKCS12/JKS signing keystore
- `PHE_KEYSTORE_PASS`: Keystore password
- `PHE_KEY_ALIAS`: Key alias
- `PHE_KEY_PASS`: Key password (optional if identical to `PHE_KEYSTORE_PASS`)

## Uninstall & Rollback

1. Disable or remove **PicoHandEnhance** in Magisk Manager and reboot.
2. Uninstall the companion app (`com.pico.handenhance`) if no longer needed.

**Emergency rollback via ADB** (if VR UI is unreachable):

```bash
adb shell "su -c 'touch /data/adb/modules/pico_hand_enhance/disable && reboot'"
```

Because all system overrides are mounted via Magisk, disabling or removing the module restores the stock PICO hand-tracking and OpenXR libraries cleanly on the next boot.

## Contributors

- [@Deadofnothing](https://github.com/Deadofnothing) — PICO Neo 3 (`A7H10`) testing and compatibility support (PR #1)
- [@YukinoStuki2](https://github.com/YukinoStuki2) — Inactive hand-tracking hint fix (PR #3)
- [@SekiDesu01](https://github.com/SekiDesu01) — Quest-style pinch menu gesture proposal and testing (Issue #4)

## License

[MIT](LICENSE)

---

Part of the **[PicoEnhance](https://wolalaqaq.github.io/PicoEnhance/)** suite ([GitHub](https://github.com/WolalaQAQ/PicoEnhance)).
