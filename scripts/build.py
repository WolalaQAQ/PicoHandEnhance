#!/usr/bin/env python3
"""
Cross-platform (Linux + Windows + macOS) builder for PicoHandEnhance.

Builds and verifies all open-source components without bundling any proprietary
Meta/PICO binaries or signing secrets:
  1. Temporary compile-time link stub for libtianti_shm_dynamic.so (never packaged)
  2. libHandTracking.so + quest_e2e_test + so_smoke_test (arm64-v8a)
  3. libopenxr_forwardloader.so (arm64-v8a + armeabi-v7a) + mm_layer_test + ARMv7 ABI check
  4. Optional host unit tests (mm_layer_test + menu_gesture_gate_test)
  5. Companion APK (PicoHandEnhance.apk) signed with user/CI keystore or ephemeral dev key
  6. pico_hand_panel (arm64-v8a) compiled with the exact APK signing certificate SHA-256 pin
  7. Base Magisk module ZIP (PicoHandEnhance-base-v<version>.zip), prepare_assets.py, and SHA256SUMS.txt
"""

from __future__ import annotations

import argparse
import hashlib
import os
import platform
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


def is_windows() -> bool:
    return platform.system() == "Windows"


_SECRET_VALUE_FLAGS = frozenset(
    {
        "-storepass",
        "-keypass",
        "-srcstorepass",
        "-deststorepass",
        "-srckeypass",
        "-destkeypass",
        "--ks-pass",
        "--key-pass",
    }
)


def _redact_secret_value(val: str) -> str:
    if val.startswith("pass:"):
        return "pass:<REDACTED>"
    if val.startswith(("env:", "file:")) or val == "stdin":
        return val
    return "<REDACTED>"


def redact_cmd(cmd: list[str]) -> list[str]:
    redacted: list[str] = []
    redact_next = False
    for arg in cmd:
        if redact_next:
            redacted.append(_redact_secret_value(arg))
            redact_next = False
            continue
        if arg in _SECRET_VALUE_FLAGS:
            redacted.append(arg)
            redact_next = True
            continue
        if "=" in arg:
            flag, val = arg.split("=", 1)
            if flag in _SECRET_VALUE_FLAGS:
                redacted.append(f"{flag}={_redact_secret_value(val)}")
                continue
        if arg.startswith("pass:"):
            redacted.append("pass:<REDACTED>")
            continue
        redacted.append(arg)
    return redacted


def run_cmd(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None, capture: bool = False) -> str:
    display = " ".join(redact_cmd(cmd))
    print(f"==> {display}")
    res = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        env=env,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.STDOUT if capture else None,
    )
    if res.returncode != 0:
        if capture and res.stdout:
            print(res.stdout)
        raise RuntimeError(f"Command failed (rc={res.returncode}): {display}")
    return res.stdout or ""


def read_module_prop() -> dict[str, str]:
    props: dict[str, str] = {}
    for line in (REPO_ROOT / "magisk" / "module.prop").read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        props[k.strip()] = v.strip()
    return props


def find_sdk(explicit: str | None) -> Path:
    candidates = []
    if explicit:
        candidates.append(Path(explicit))
    for env_key in ("ANDROID_SDK_ROOT", "ANDROID_HOME"):
        val = os.environ.get(env_key)
        if val:
            candidates.append(Path(val))
    candidates.append(Path.home() / ".cache" / "pico-android" / "sdk")
    if is_windows():
        local_app_data = os.environ.get("LOCALAPPDATA")
        if local_app_data:
            candidates.append(Path(local_app_data) / "Android" / "Sdk")
        else:
            candidates.append(Path.home() / "AppData" / "Local" / "Android" / "Sdk")
    elif platform.system() == "Darwin":
        candidates.append(Path.home() / "Library" / "Android" / "sdk")
    candidates.append(Path.home() / "Android" / "Sdk")
    for c in candidates:
        if c.is_dir() and (c / "build-tools").is_dir():
            return c.resolve()
    raise FileNotFoundError("Android SDK not found. Pass --sdk or set ANDROID_HOME / ANDROID_SDK_ROOT.")


def find_ndk(explicit: str | None, sdk_root: Path) -> Path:
    candidates = []
    if explicit:
        candidates.append(Path(explicit))
    for env_key in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "NDK_HOME"):
        val = os.environ.get(env_key)
        if val:
            candidates.append(Path(val))
    ndk_parent = sdk_root / "ndk"
    if ndk_parent.is_dir():
        pinned = ndk_parent / "26.1.10909125"
        if pinned.is_dir():
            candidates.append(pinned)
        for child in sorted(ndk_parent.iterdir(), reverse=True):
            if child.is_dir():
                candidates.append(child)
    for c in candidates:
        if (c / "toolchains" / "llvm" / "prebuilt").is_dir():
            return c.resolve()
    raise FileNotFoundError("Android NDK not found. Pass --ndk or set ANDROID_NDK_HOME.")


def read_ndk_revision(ndk_root: Path) -> str | None:
    prop_file = ndk_root / "source.properties"
    if not prop_file.is_file():
        return None
    for line in prop_file.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        if k.strip() == "Pkg.Revision":
            return v.strip()
    return None


def find_jdk(explicit: str | None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    for env_key in ("JAVA_HOME_17_X64", "JAVA_HOME"):
        val = os.environ.get(env_key)
        if val:
            candidates.append(Path(val))
    cache_root = Path.home() / ".cache" / "pico-android"
    if cache_root.is_dir():
        for child in sorted(cache_root.glob("jdk-17*"), reverse=True):
            if child.is_dir():
                candidates.append(child)

    system = platform.system()
    if system == "Darwin":
        java_home_tool = Path("/usr/libexec/java_home")
        if java_home_tool.is_file():
            for version_spec in ("17", "17+"):
                try:
                    res = subprocess.run(
                        [str(java_home_tool), "-v", version_spec],
                        text=True,
                        stdout=subprocess.PIPE,
                        stderr=subprocess.DEVNULL,
                    )
                    if res.returncode == 0 and res.stdout.strip():
                        candidates.append(Path(res.stdout.strip()))
                except OSError:
                    pass
        candidates.extend(
            [
                Path("/Applications/Android Studio.app/Contents/jbr/Contents/Home"),
                Path.home() / "Applications" / "Android Studio.app" / "Contents" / "jbr" / "Contents" / "Home",
            ]
        )
    elif system == "Windows":
        prog_files = os.environ.get("ProgramFiles")
        if prog_files:
            candidates.append(Path(prog_files) / "Android" / "Android Studio" / "jbr")
        local_app_data = os.environ.get("LOCALAPPDATA")
        if local_app_data:
            candidates.append(Path(local_app_data) / "Programs" / "Android Studio" / "jbr")
    else:
        candidates.extend(
            [
                Path("/opt/android-studio/jbr"),
                Path.home() / "android-studio" / "jbr",
            ]
        )

    javac_exe = "javac.exe" if is_windows() else "javac"
    keytool_exe = "keytool.exe" if is_windows() else "keytool"

    def is_valid_jdk(path: Path) -> bool:
        if not ((path / "bin" / javac_exe).is_file() and (path / "bin" / keytool_exe).is_file()):
            return False
        # macOS ships stub /usr/bin/javac and /usr/bin/keytool even without a JDK installed.
        if system == "Darwin" and path.resolve() == Path("/usr"):
            return False
        return True

    for c in candidates:
        if is_valid_jdk(c):
            return c.resolve()

    javac_path = shutil.which("javac")
    if javac_path:
        jdk_home = Path(javac_path).resolve().parent.parent
        if is_valid_jdk(jdk_home):
            return jdk_home
    raise FileNotFoundError("JDK 17+ not found. Pass --jdk or set JAVA_HOME.")


def find_build_tools(sdk_root: Path) -> Path:
    bt_root = sdk_root / "build-tools"
    preferred = bt_root / "35.0.0"
    if preferred.is_dir():
        return preferred
    versions = sorted([d for d in bt_root.iterdir() if d.is_dir()], reverse=True)
    if not versions:
        raise FileNotFoundError(f"No Android build-tools found under {bt_root}")
    return versions[0]


def find_android_jar(sdk_root: Path) -> Path:
    plat_root = sdk_root / "platforms"
    for api in ("android-35", "android-34"):
        jar = plat_root / api / "android.jar"
        if jar.is_file():
            return jar
    jars = sorted(plat_root.glob("android-*/android.jar"), reverse=True)
    if not jars:
        raise FileNotFoundError(f"No android.jar found under {plat_root}")
    return jars[0]


def ndk_host_bin(ndk_root: Path) -> Path:
    prebuilt = ndk_root / "toolchains" / "llvm" / "prebuilt"
    host_tags = ["windows-x86_64"] if is_windows() else ["linux-x86_64", "darwin-arm64", "darwin-x86_64"]
    for tag in host_tags:
        p = prebuilt / tag / "bin"
        if p.is_dir():
            return p
    dirs = [d / "bin" for d in prebuilt.iterdir() if (d / "bin").is_dir()]
    if not dirs:
        raise FileNotFoundError(f"No NDK LLVM prebuilt bin found under {prebuilt}")
    return dirs[0]


def tool_exe(directory: Path, base: str, *, bat_on_win: bool = False, cmd_on_win: bool = False) -> str:
    if is_windows():
        if bat_on_win:
            return str(directory / f"{base}.bat")
        if cmd_on_win:
            return str(directory / f"{base}.cmd")
        return str(directory / f"{base}.exe")
    return str(directory / base)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_elf(
    readelf: str,
    llvm_nm: str,
    so_path: Path,
    *,
    elf_class: str,
    elf_machine: str,
    soname: str,
    allowed_needed: set[str],
    required_exports: list[str],
    required_undef: list[str] | None = None,
) -> None:
    hdr = run_cmd([readelf, "-h", str(so_path)], capture=True)
    if not re.search(rf"Class:\s+{re.escape(elf_class)}\b", hdr):
        raise RuntimeError(f"Wrong ELF class in {so_path} (expected {elf_class})")
    if not re.search(rf"Machine:\s+{re.escape(elf_machine)}\b", hdr):
        raise RuntimeError(f"Wrong ELF machine in {so_path} (expected {elf_machine})")

    dyn = run_cmd([readelf, "-d", str(so_path)], capture=True)
    if f"[{soname}]" not in dyn:
        raise RuntimeError(f"Missing SONAME [{soname}] in {so_path}")

    for m in re.finditer(r"Shared library:\s+\[([^\]]+)\]", dyn):
        dep = m.group(1)
        if dep not in allowed_needed:
            raise RuntimeError(f"Disallowed DT_NEEDED '{dep}' in {so_path} (allowed: {sorted(allowed_needed)})")

    syms = run_cmd([llvm_nm, "-D", "--defined-only", str(so_path)], capture=True)
    for req in required_exports:
        if not re.search(rf"\b{re.escape(req)}\b", syms):
            raise RuntimeError(f"Missing required export '{req}' in {so_path}")

    if required_undef:
        undef = run_cmd([llvm_nm, "-D", "--undefined-only", str(so_path)], capture=True)
        for req in required_undef:
            if req not in undef:
                raise RuntimeError(f"Missing expected undefined symbol '{req}' in {so_path}")


def ensure_keystore(
    args: argparse.Namespace,
    keytool: str,
    build_dir: Path,
) -> tuple[Path, str, str, str]:
    ks_path_str = args.keystore or os.environ.get("PHE_KEYSTORE_PATH", "")
    ks_pass = args.ks_pass or os.environ.get("PHE_KEYSTORE_PASS", "")
    key_alias = args.key_alias or os.environ.get("PHE_KEY_ALIAS", "")
    key_pass = args.key_pass or os.environ.get("PHE_KEY_PASS", "")

    if ks_path_str:
        ks_path = Path(ks_path_str).resolve()
        if not ks_path.is_file():
            raise FileNotFoundError(f"Keystore not found: {ks_path}")
        if not ks_pass:
            raise ValueError("Keystore password is required (pass --ks-pass or set PHE_KEYSTORE_PASS).")
        if not key_alias:
            raise ValueError("Key alias is required (pass --key-alias or set PHE_KEY_ALIAS).")
        if not key_pass:
            key_pass = ks_pass
        return ks_path, ks_pass, key_alias, key_pass

    if not args.allow_ephemeral_keystore:
        raise RuntimeError(
            "No signing keystore supplied. Provide --keystore / PHE_KEYSTORE_PATH, "
            "or pass --allow-ephemeral-keystore for local development / CI test builds."
        )

    ks_path = build_dir / "ephemeral-dev.keystore"
    ks_pass = "picohandenhance"
    key_alias = "picohandenhance"
    key_pass = ks_pass
    if not ks_path.is_file():
        keytool_env = os.environ.copy()
        keytool_env["PHE_BUILD_KS_PASS"] = ks_pass
        keytool_env["PHE_BUILD_KEY_PASS"] = key_pass
        run_cmd(
            [
                keytool,
                "-genkeypair",
                "-v",
                "-keystore",
                str(ks_path),
                "-storetype",
                "PKCS12",
                "-alias",
                key_alias,
                "-keyalg",
                "RSA",
                "-keysize",
                "2048",
                "-validity",
                "3650",
                "-storepass:env",
                "PHE_BUILD_KS_PASS",
                "-keypass:env",
                "PHE_BUILD_KEY_PASS",
                "-dname",
                "CN=PicoHandEnhance Dev, O=PicoHandEnhance, C=US",
            ],
            env=keytool_env,
        )
    return ks_path, ks_pass, key_alias, key_pass


def build_apk(
    *,
    sdk_root: Path,
    jdk_root: Path,
    build_dir: Path,
    version_name: str,
    version_code: str,
    ks_path: Path,
    ks_pass: str,
    key_alias: str,
    key_pass: str,
    release_apk_out: Path,
    handtest_so: Path | None = None,
) -> tuple[Path, str]:
    bt = find_build_tools(sdk_root)
    android_jar = find_android_jar(sdk_root)
    jdk_bin = jdk_root / "bin"

    javac = tool_exe(jdk_bin, "javac")
    aapt2 = tool_exe(bt, "aapt2")
    d8 = tool_exe(bt, "d8", bat_on_win=True)
    zipalign = tool_exe(bt, "zipalign")
    apksigner = tool_exe(bt, "apksigner", bat_on_win=True)

    env = os.environ.copy()
    env["JAVA_HOME"] = str(jdk_root)
    env["PATH"] = f"{jdk_bin}{os.pathsep}{env.get('PATH', '')}"

    app_root = REPO_ROOT / "app"
    app_build = build_dir / "app"
    obj_dir = app_build / "obj"
    gen_dir = obj_dir / "gen"
    cls_dir = obj_dir / "classes"
    dex_dir = obj_dir / "dex"
    if obj_dir.exists():
        shutil.rmtree(obj_dir)
    for d in (app_build, obj_dir, gen_dir, cls_dir, dex_dir):
        d.mkdir(parents=True, exist_ok=True)

    res_zip = obj_dir / "res.zip"
    unaligned_apk = obj_dir / "unaligned.apk"
    staged_apk = app_build / f"PicoHandEnhance.staging.{os.getpid()}.apk"

    run_cmd([aapt2, "compile", "--dir", str(app_root / "res"), "-o", str(res_zip)], env=env)
    run_cmd(
        [
            aapt2,
            "link",
            "-o",
            str(unaligned_apk),
            "-I",
            str(android_jar),
            "--manifest",
            str(app_root / "AndroidManifest.xml"),
            "--java",
            str(gen_dir),
            "--min-sdk-version",
            "29",
            "--target-sdk-version",
            "34",
            "--version-code",
            version_code,
            "--version-name",
            version_name,
            "--auto-add-overlay",
            str(res_zip),
        ],
        env=env,
    )

    # Verify zero permissions in compiled APK manifest
    badging = run_cmd([aapt2, "dump", "badging", str(unaligned_apk)], env=env, capture=True)
    if re.search(r"(?m)^uses-permission:", badging):
        raise RuntimeError(f"Companion APK must declare ZERO permissions! Found in badging:\n{badging}")

    java_files = sorted([str(p) for p in gen_dir.rglob("*.java")] + [str(p) for p in (app_root / "src").rglob("*.java")])
    run_cmd(
        [
            javac,
            "-encoding",
            "UTF-8",
            "-source",
            "11",
            "-target",
            "11",
            "-Xlint:-options",
            "-cp",
            str(android_jar),
            "-d",
            str(cls_dir),
            *java_files,
        ],
        env=env,
    )

    class_files = sorted(str(p) for p in cls_dir.rglob("*.class"))
    run_cmd([d8, "--min-api", "29", "--lib", str(android_jar), "--output", str(dex_dir), *class_files], env=env)
    dex_file = dex_dir / "classes.dex"
    if not dex_file.is_file():
        raise RuntimeError("d8 did not produce classes.dex")

    with zipfile.ZipFile(unaligned_apk, "a", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        zf.write(dex_file, "classes.dex")
        if handtest_so is not None and handtest_so.is_file():
            # Store native .so uncompressed so zipalign -p 4 page-aligns it for Android 10+ direct mmap.
            zf.write(handtest_so, "lib/arm64-v8a/libphe_handtest.so", compress_type=zipfile.ZIP_STORED)

    try:
        if staged_apk.exists():
            staged_apk.unlink()
        run_cmd([zipalign, "-p", "-f", "4", str(unaligned_apk), str(staged_apk)], env=env)
        sign_env = env.copy()
        sign_env["PHE_BUILD_KS_PASS"] = ks_pass
        sign_env["PHE_BUILD_KEY_PASS"] = key_pass
        run_cmd(
            [
                apksigner,
                "sign",
                "--v1-signing-enabled",
                "true",
                "--v2-signing-enabled",
                "true",
                "--v3-signing-enabled",
                "true",
                "--ks",
                str(ks_path),
                "--ks-pass",
                "env:PHE_BUILD_KS_PASS",
                "--ks-key-alias",
                key_alias,
                "--key-pass",
                "env:PHE_BUILD_KEY_PASS",
                str(staged_apk),
            ],
            env=sign_env,
        )
        run_cmd([zipalign, "-c", "-p", "4", str(staged_apk)], env=env)
        verify_out = run_cmd([apksigner, "verify", "--verbose", "--print-certs", str(staged_apk)], env=env, capture=True)
        m = re.search(r"Signer #1 certificate SHA-256 digest:\s*([0-9a-fA-F]{64})", verify_out)
        if not m:
            raise RuntimeError(f"Failed to parse signer certificate SHA-256 from apksigner output:\n{verify_out}")
        cert_sha256 = m.group(1).lower()

        release_apk_out.parent.mkdir(parents=True, exist_ok=True)
        staged_apk.replace(release_apk_out)
        idsig = Path(f"{staged_apk}.idsig")
        if idsig.exists():
            idsig.unlink()
        return release_apk_out, cert_sha256
    except Exception:
        if staged_apk.exists():
            staged_apk.unlink()
        raise


def _zip_info(arcname: str, mode: int) -> zipfile.ZipInfo:
    zi = zipfile.ZipInfo(arcname)
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.create_system = 3  # Unix
    zi.external_attr = ((stat.S_IFREG | mode) & 0xFFFF) << 16
    return zi


def pack_base_magisk_zip(
    out_zip: Path,
    *,
    handtracking_so: Path,
    fl64_so: Path,
    fl32_so: Path,
    panel_bin: Path,
) -> Path:
    """Pack pure open-source base Magisk ZIP (ZERO Quest/PICO proprietary files)."""
    out_zip.parent.mkdir(parents=True, exist_ok=True)
    magisk_dir = REPO_ROOT / "magisk"
    text_entries = [
        ("META-INF/com/google/android/update-binary", magisk_dir / "META-INF/com/google/android/update-binary", 0o755),
        ("META-INF/com/google/android/updater-script", magisk_dir / "META-INF/com/google/android/updater-script", 0o644),
        ("module.prop", magisk_dir / "module.prop", 0o644),
        ("customize.sh", magisk_dir / "customize.sh", 0o644),
        ("post-fs-data.sh", magisk_dir / "post-fs-data.sh", 0o755),
        ("service.sh", magisk_dir / "service.sh", 0o755),
    ]
    bin_entries = [
        ("system/lib64/libHandTracking.so", handtracking_so, 0o644),
        ("system/lib64/libopenxr_forwardloader.so", fl64_so, 0o644),
        ("system/lib/libopenxr_forwardloader.so", fl32_so, 0o644),
        ("bin/pico_hand_panel", panel_bin, 0o755),
    ]

    with tempfile.NamedTemporaryFile(dir=out_zip.parent, prefix=".phe-base-", suffix=".zip.tmp", delete=False) as tf:
        tmp_zip = Path(tf.name)
    try:
        with zipfile.ZipFile(tmp_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            for arc, src, mode in text_entries:
                data = src.read_text(encoding="utf-8").replace("\r\n", "\n").encode("utf-8")
                zf.writestr(_zip_info(arc, mode), data)
            for arc, src, mode in bin_entries:
                zf.writestr(_zip_info(arc, mode), src.read_bytes())

        exp_hashes = {arc: sha256_file(src) for arc, src, _ in bin_entries}
        with zipfile.ZipFile(tmp_zip, "r") as zf:
            bad = zf.testzip()
            if bad is not None:
                raise RuntimeError(f"Corrupt zip entry: {bad}")
            for arc, exp in exp_hashes.items():
                got = hashlib.sha256(zf.read(arc)).hexdigest()
                if got != exp:
                    raise RuntimeError(f"SHA-256 mismatch for {arc}: got {got}, expected {exp}")
        tmp_zip.replace(out_zip)
        return out_zip
    except Exception:
        if tmp_zip.exists():
            tmp_zip.unlink()
        raise


def resolve_host_cxx() -> list[str] | None:
    compiler = shutil.which("clang++") or shutil.which("g++")
    if compiler:
        return [compiler]
    zig = shutil.which("zig")
    if zig:
        return [zig, "c++"]
    return None


def run_host_mm_test(build_dir: Path) -> None:
    cxx = resolve_host_cxx()
    if not cxx:
        print("==> Skipping host tests (no host clang++/g++/zig found on PATH)")
        return
    mm_dir = REPO_ROOT / "native" / "openxr_multimodal"
    ht_dir = REPO_ROOT / "native" / "handtracking"
    abi_dir = REPO_ROOT / "native" / "abi"
    host_dir = build_dir / "host"
    host_dir.mkdir(parents=True, exist_ok=True)
    ext = ".exe" if is_windows() else ""
    win_defs = ["-D_CRT_SECURE_NO_WARNINGS"] if is_windows() else []
    link_m = [] if is_windows() else ["-lm"]

    mm_bin = host_dir / f"mm_layer_test{ext}"
    run_cmd(
        [
            *cxx,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            *win_defs,
            f"-I{mm_dir}",
            str(mm_dir / "xrshell_hand_mesh.cpp"),
            str(mm_dir / "mm_layer.cpp"),
            str(mm_dir / "mm_layer_test.cpp"),
            "-o",
            str(mm_bin),
            *link_m,
        ]
    )
    out = run_cmd([str(mm_bin)], capture=True)
    print(out.strip())
    if "ALL mm_layer_test CHECKS PASSED!" not in out:
        raise RuntimeError("Host mm_layer_test did not report PASS")

    mg_bin = host_dir / f"menu_gesture_gate_test{ext}"
    run_cmd(
        [
            *cxx,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            *win_defs,
            f"-I{ht_dir}",
            f"-I{abi_dir}",
            str(ht_dir / "menu_gesture_gate_test.cpp"),
            "-o",
            str(mg_bin),
            *link_m,
        ]
    )
    mg_out = run_cmd([str(mg_bin)], capture=True)
    print(mg_out.strip())
    if "ALL menu_gesture_gate_test CHECKS PASSED!" not in mg_out:
        raise RuntimeError("Host menu_gesture_gate_test did not report PASS")

    qmg_bin = host_dir / f"quest_mg30_test{ext}"
    run_cmd(
        [
            *cxx,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-DQUEST_HOST_CPU_ONLY",
            *win_defs,
            f"-I{ht_dir}",
            f"-I{abi_dir}",
            str(ht_dir / "pico_camera_native.cpp"),
            str(ht_dir / "quest_engine.cpp"),
            str(ht_dir / "quest_mg30_test.cpp"),
            "-o",
            str(qmg_bin),
            *link_m,
        ]
    )
    qmg_out = run_cmd([str(qmg_bin)], capture=True)
    print(qmg_out.strip())
    if "ALL quest_mg30_test CHECKS PASSED!" not in qmg_out:
        raise RuntimeError("Host quest_mg30_test did not report PASS")


def main() -> int:
    parser = argparse.ArgumentParser(description="Build PicoHandEnhance native libraries, APK, and base Magisk module.")
    parser.add_argument("--sdk", help="Path to Android SDK root")
    parser.add_argument("--ndk", help="Path to Android NDK root")
    parser.add_argument(
        "--expect-ndk-version",
        help="Fail if resolved NDK source.properties Pkg.Revision does not match this exact version",
    )
    parser.add_argument("--jdk", help="Path to JDK 17+ home")
    parser.add_argument("--build-dir", default=str(REPO_ROOT / "build"), help="Output build directory")
    parser.add_argument("--keystore", help="Path to APK signing keystore (or set PHE_KEYSTORE_PATH)")
    parser.add_argument("--ks-pass", help="Keystore password (or set PHE_KEYSTORE_PASS)")
    parser.add_argument("--key-alias", help="Signing key alias (or set PHE_KEY_ALIAS)")
    parser.add_argument("--key-pass", help="Signing key password (or set PHE_KEY_PASS)")
    parser.add_argument(
        "--allow-ephemeral-keystore",
        action="store_true",
        help="Generate a temporary dev keystore under build/ when no persistent keystore is supplied",
    )
    parser.add_argument("--test-host", action="store_true", help="Compile and run host mm_layer_test and menu_gesture_gate_test")
    args = parser.parse_args()

    props = read_module_prop()
    version = props["version"]
    version_code = props["versionCode"]

    build_dir = Path(args.build_dir).resolve()
    release_dir = build_dir / "release"
    build_dir.mkdir(parents=True, exist_ok=True)
    release_dir.mkdir(parents=True, exist_ok=True)

    sdk_root = find_sdk(args.sdk)
    ndk_root = find_ndk(args.ndk, sdk_root)
    ndk_revision = read_ndk_revision(ndk_root)
    print(f"==> Resolved Android NDK: {ndk_root} (Pkg.Revision={ndk_revision or 'unknown'})")
    if args.expect_ndk_version and ndk_revision != args.expect_ndk_version:
        raise RuntimeError(
            f"Android NDK version mismatch: {ndk_root} has Pkg.Revision={ndk_revision!r}, "
            f"expected {args.expect_ndk_version!r}"
        )
    jdk_root = find_jdk(args.jdk)
    ndk_bin = ndk_host_bin(ndk_root)

    clang64 = tool_exe(ndk_bin, "aarch64-linux-android29-clang++", cmd_on_win=True)
    clang32 = tool_exe(ndk_bin, "armv7a-linux-androideabi29-clang++", cmd_on_win=True)
    readelf = tool_exe(ndk_bin, "llvm-readelf")
    llvm_nm = tool_exe(ndk_bin, "llvm-nm")
    keytool = tool_exe(jdk_root / "bin", "keytool")

    # 1. Build temporary compile-time stub for libtianti_shm_dynamic.so (never packaged)
    stub_dir = build_dir / "stubs"
    stub_dir.mkdir(parents=True, exist_ok=True)
    tianti_stub_so = stub_dir / "libtianti_shm_dynamic.so"
    run_cmd(
        [
            clang64,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fPIC",
            "-shared",
            "-fvisibility=hidden",
            "-static-libstdc++",
            f"-I{REPO_ROOT / 'native' / 'abi'}",
            str(REPO_ROOT / "native" / "stubs" / "tianti_shm_stub.cpp"),
            "-o",
            str(tianti_stub_so),
            "-Wl,-soname,libtianti_shm_dynamic.so",
            "-Wl,--exclude-libs,ALL",
        ]
    )

    # 2. Build libHandTracking.so + quest_e2e_test + so_smoke_test
    ht_dir = REPO_ROOT / "native" / "handtracking"
    hta_dir = REPO_ROOT / "native" / "hta_engine"
    abi_dir = REPO_ROOT / "native" / "abi"
    ht_out = build_dir / "handtracking"
    ht_out.mkdir(parents=True, exist_ok=True)

    ht_so = ht_out / "libHandTracking.so"
    common_inc = [f"-I{ht_dir}", f"-I{hta_dir}", f"-I{abi_dir}"]
    common_srcs = [
        str(hta_dir / "hta_engine.cpp"),
        str(ht_dir / "pico_camera_native.cpp"),
        str(ht_dir / "quest_engine.cpp"),
    ]
    run_cmd(
        [
            clang64,
            "-std=c++17",
            "-O3",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fPIC",
            "-shared",
            "-fvisibility=hidden",
            "-static-libstdc++",
            *common_inc,
            *common_srcs,
            str(ht_dir / "pico_handtracking_entry.cpp"),
            "-o",
            str(ht_so),
            f"-L{stub_dir}",
            "-ltianti_shm_dynamic",
            "-llog",
            "-ldl",
            "-lm",
            "-Wl,--exclude-libs,ALL",
            f"-Wl,--version-script={ht_dir / 'exports.map'}",
            "-Wl,-soname,libHandTracking.so",
            "-Wl,--no-undefined",
        ]
    )
    verify_elf(
        readelf,
        llvm_nm,
        ht_so,
        elf_class="ELF64",
        elf_machine="AArch64",
        soname="libHandTracking.so",
        allowed_needed={"libtianti_shm_dynamic.so", "liblog.so", "libdl.so", "libm.so", "libc.so"},
        required_exports=[
            "initializeHandTrackingProcess",
            "shutdownHandTrackingProcess",
            "inputImageForHandTrackingProcess",
            "handStateCallbackRegister",
            "setParam",
            "getHandStateNewAxis",
        ],
        required_undef=[
            "_ZN9waterdrop23NamedSharedMemoryHolderC1ERKNS_23NamedSharedMemoryParamsE",
            "_ZN9waterdrop23NamedSharedMemoryHolder4InitEv",
            "_ZN9waterdrop23NamedSharedMemoryHolder13TryLockMemoryEi",
            "_ZN9waterdrop23NamedSharedMemoryHolder9GetMemoryEPPv",
            "_ZN9waterdrop23NamedSharedMemoryHolder12UnLockMemoryEv",
        ],
    )

    run_cmd(
        [
            clang64,
            "-std=c++17",
            "-O3",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fPIE",
            "-pie",
            "-static-libstdc++",
            *common_inc,
            *common_srcs,
            str(ht_dir / "quest_e2e_test.cpp"),
            "-o",
            str(ht_out / "quest_e2e_test"),
            "-ldl",
            "-lm",
        ]
    )
    run_cmd(
        [
            clang64,
            "-std=c++17",
            "-O3",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fPIE",
            "-pie",
            "-static-libstdc++",
            f"-I{abi_dir}",
            str(ht_dir / "so_smoke_test.cpp"),
            "-o",
            str(ht_out / "so_smoke_test"),
            "-ldl",
            "-lm",
        ]
    )

    # 3. Build 64-bit & 32-bit OpenXR forwardloader + mm_layer_test + ARMv7 ABI check
    mm_dir = REPO_ROOT / "native" / "openxr_multimodal"
    mm_out64 = build_dir / "openxr_multimodal" / "arm64-v8a"
    mm_out32 = build_dir / "openxr_multimodal" / "armeabi-v7a"
    mm_out64.mkdir(parents=True, exist_ok=True)
    mm_out32.mkdir(parents=True, exist_ok=True)

    fl64 = mm_out64 / "libopenxr_forwardloader.so"
    fl32 = mm_out32 / "libopenxr_forwardloader.so"
    mm_srcs = [
        str(mm_dir / "xrshell_hand_mesh.cpp"),
        str(mm_dir / "mm_layer.cpp"),
        str(mm_dir / "openxr_forwardloader_mm.cpp"),
    ]
    mm_common = [
        "-std=c++17",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fPIC",
        "-shared",
        "-fvisibility=hidden",
        "-static-libstdc++",
        f"-I{mm_dir}",
    ]
    for cc, out_so, cls, mach in [
        (clang64, fl64, "ELF64", "AArch64"),
        (clang32, fl32, "ELF32", "ARM"),
    ]:
        run_cmd(
            [
                cc,
                *mm_common,
                *mm_srcs,
                "-o",
                str(out_so),
                "-llog",
                "-lz",
                "-lm",
                "-Wl,--exclude-libs,ALL",
                f"-Wl,--version-script={mm_dir / 'exports.map'}",
                "-Wl,-soname,libopenxr_forwardloader.so",
                "-Wl,--no-undefined",
            ]
        )
        verify_elf(
            readelf,
            llvm_nm,
            out_so,
            elf_class=cls,
            elf_machine=mach,
            soname="libopenxr_forwardloader.so",
            allowed_needed={"liblog.so", "libz.so", "libm.so", "libc.so", "libdl.so"},
            required_exports=["vm", "JNI_OnLoad", "xrInitializeLoaderKHR", "xrNegotiateLoaderRuntimeInterface"],
        )

    run_cmd(
        [
            clang64,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fPIE",
            "-pie",
            "-static-libstdc++",
            f"-I{mm_dir}",
            str(mm_dir / "xrshell_hand_mesh.cpp"),
            str(mm_dir / "mm_layer.cpp"),
            str(mm_dir / "mm_layer_test.cpp"),
            "-o",
            str(build_dir / "openxr_multimodal" / "mm_layer_test"),
            "-llog",
            "-lz",
            "-lm",
        ]
    )
    arm32_obj = build_dir / "openxr_multimodal" / "mm_layer_test_arm32.o"
    run_cmd(
        [
            clang32,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-c",
            f"-I{mm_dir}",
            str(mm_dir / "mm_layer_test.cpp"),
            "-o",
            str(arm32_obj),
        ]
    )
    arm32_obj.unlink(missing_ok=True)

    if args.test_host:
        run_host_mm_test(build_dir)

    # 4. Build native OpenXR VR tester JNI library + sign companion APK so we know the exact cert SHA-256
    handtest_so = build_dir / "app" / "libphe_handtest.so"
    handtest_so.parent.mkdir(parents=True, exist_ok=True)
    run_cmd(
        [
            clang64,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fPIC",
            "-shared",
            "-fvisibility=hidden",
            "-static-libstdc++",
            f"-I{mm_dir}",
            str(REPO_ROOT / "native" / "handtest" / "phe_handtest_jni.cpp"),
            "-o",
            str(handtest_so),
            "-llog",
            "-ldl",
            "-lEGL",
            "-lGLESv3",
            "-ljnigraphics",
            "-lm",
            "-Wl,--exclude-libs,ALL",
            "-Wl,-soname,libphe_handtest.so",
            "-Wl,--no-undefined",
        ]
    )

    ks_path, ks_pass, key_alias, key_pass = ensure_keystore(args, keytool, build_dir)
    release_apk = release_dir / f"PicoHandEnhance-v{version}.apk"
    apk_path, cert_sha256 = build_apk(
        sdk_root=sdk_root,
        jdk_root=jdk_root,
        build_dir=build_dir,
        version_name=version,
        version_code=version_code,
        ks_path=ks_path,
        ks_pass=ks_pass,
        key_alias=key_alias,
        key_pass=key_pass,
        release_apk_out=release_apk,
        handtest_so=handtest_so,
    )
    print(f"==> Companion APK signed with cert SHA-256: {cert_sha256}")

    # 5. Build pico_hand_panel with compile-time certificate pin matching the built APK
    panel_out = build_dir / "panel" / "pico_hand_panel"
    panel_out.parent.mkdir(parents=True, exist_ok=True)
    run_cmd(
        [
            clang64,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fPIE",
            "-pie",
            "-static-libstdc++",
            f'-DPHE_PINNED_CERT_SHA256="{cert_sha256}"',
            str(REPO_ROOT / "native" / "panel" / "pico_hand_panel.cpp"),
            "-o",
            str(panel_out),
            "-llog",
        ]
    )

    # 6. Pack pure open-source base Magisk module ZIP (no Quest models, no PICO orig .so)
    base_zip = release_dir / f"PicoHandEnhance-base-v{version}.zip"
    pack_base_magisk_zip(
        base_zip,
        handtracking_so=ht_so,
        fl64_so=fl64,
        fl32_so=fl32,
        panel_bin=panel_out,
    )

    # 7. Copy prepare_assets.py and write SHA256SUMS.txt
    release_prepare = release_dir / "prepare_assets.py"
    shutil.copy2(REPO_ROOT / "scripts" / "prepare_assets.py", release_prepare)

    sums_lines = [
        f"{sha256_file(base_zip)}  {base_zip.name}",
        f"{sha256_file(apk_path)}  {apk_path.name}",
        f"{sha256_file(release_prepare)}  {release_prepare.name}",
    ]
    sums_path = release_dir / "SHA256SUMS.txt"
    sums_path.write_text("\n".join(sums_lines) + "\n", encoding="utf-8")

    print("\nBuild & verification succeeded:")
    print(f"  Base Magisk ZIP : {base_zip} ({base_zip.stat().st_size:,} B)")
    print(f"  Companion APK   : {apk_path} ({apk_path.stat().st_size:,} B)")
    print(f"  Prepare Script  : {release_prepare} ({release_prepare.stat().st_size:,} B)")
    print(f"  Pinned Cert     : {cert_sha256}")
    print(f"  SHA256SUMS      : {sums_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
