import builtins
import bz2
import hashlib
import http.client
import io
import lzma
import pickle
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import urllib.error
import zipfile
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import check_repo
import prepare_assets


def _write_valid_base_zip(
    path: Path,
    *,
    omit: set[str] | None = None,
    overrides: dict[str, bytes] | None = None,
    extra: dict[str, bytes] | None = None,
) -> None:
    omit = omit or set()
    overrides = overrides or {}
    extra = extra or {}
    defaults: dict[str, bytes] = {
        "META-INF/com/google/android/update-binary": b"#!/sbin/sh\n",
        "META-INF/com/google/android/updater-script": b"#MAGISK\n",
        "module.prop": b"id=pico_hand_enhance\nversion=v1.0.0\n",
        "customize.sh": b"ui_print ok\n",
        "post-fs-data.sh": b"#!/system/bin/sh\n",
        "service.sh": b"#!/system/bin/sh\n",
        "system/lib64/libHandTracking.so": b"\x7fELF",
        "system/lib64/libopenxr_forwardloader.so": b"\x7fELF",
        "system/lib/libopenxr_forwardloader.so": b"\x7fELF",
        "bin/pico_hand_panel": b"\x7fELF",
    }
    with zipfile.ZipFile(path, "w") as zf:
        for name, content in defaults.items():
            if name in omit:
                continue
            zf.writestr(name, overrides.get(name, content))
        for name, content in extra.items():
            zf.writestr(name, content)


class TestPrepareAssets(unittest.TestCase):
    def test_msgpack_roundtrip(self) -> None:
        # {"a": [1, -2, True, False, None, "ok"]}
        payload = bytes(
            [
                0x81,
                0xA1, ord("a"),
                0x96,
                0x01,
                0xFE,
                0xC3,
                0xC2,
                0xC0,
                0xA2, ord("o"), ord("k"),
            ]
        )
        self.assertEqual(prepare_assets.unpack_msgpack(payload), {"a": [1, -2, True, False, None, "ok"]})

    def test_find_payload_bin_in_zip(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            zp = Path(td) / "ota.zip"
            payload_data = b"CrAU" + b"\x00" * 120
            with zipfile.ZipFile(zp, "w", compression=zipfile.ZIP_STORED) as zf:
                zf.writestr("META-INF/com/android/metadata", b"ota-type=AB\n")
                zf.writestr("payload.bin", payload_data)

            src, fh = prepare_assets.open_local_range_source(zp)
            try:
                off, sz = prepare_assets.find_payload_bin_offset_in_zip(src)
                self.assertEqual(sz, len(payload_data))
                self.assertEqual(src.read_at(off, 4), b"CrAU")
            finally:
                fh.close()

    def test_load_op_table_from_synthetic_elf64(self) -> None:
        # Minimal ELF64 with 1 PT_LOAD, .shstrtab, .dynstr, .dynsym, .rela.dyn, and 2 op strings.
        # Layout:
        #   0x0000: ELF header (64 B)
        #   0x0040: PT_LOAD (56 B) covering [0x0000 .. 0x0400)
        #   0x0100: op table (2 x 8B pointers)
        #   0x0120: strings ("INPUT\0OUTPUT\0")
        #   0x0140: .dynstr ("\0hta_hexagon_nn_op_names\0")
        #   0x0180: .dynsym (2 entries x 24B)
        #   0x01C0: .rela.dyn (2 entries x 24B, R_AARCH64_RELATIVE = 1027)
        #   0x0200: .shstrtab ("\0.shstrtab\0.dynstr\0.dynsym\0.rela.dyn\0")
        #   0x0240: 5 section headers x 64B = 320B -> ends at 0x0380
        buf = bytearray(0x400)
        # ELF header
        buf[0:16] = b"\x7fELF\x02\x01\x01" + b"\x00" * 9
        struct.pack_into("<HHIQQQIHHHHHH", buf, 16, 3, 183, 1, 0, 0x40, 0x240, 0, 64, 56, 1, 64, 5, 1)
        # PT_LOAD
        struct.pack_into("<IIQQQQQQ", buf, 0x40, 1, 5, 0, 0, 0, 0x400, 0x400, 0x1000)
        # Op strings at 0x120
        buf[0x120 : 0x120 + 13] = b"INPUT\x00OUTPUT\x00"
        # .dynstr at 0x140
        dynstr = b"\x00hta_hexagon_nn_op_names\x00"
        buf[0x140 : 0x140 + len(dynstr)] = dynstr
        # .dynsym at 0x180 (entry 0 null, entry 1 hta_hexagon_nn_op_names at VA 0x100, size 16)
        struct.pack_into("<IBBHQQ", buf, 0x180 + 24, 1, 0x11, 0, 1, 0x100, 16)
        # .rela.dyn at 0x1C0 (two R_AARCH64_RELATIVE entries)
        struct.pack_into("<QQq", buf, 0x1C0, 0x100, 1027, 0x120)
        struct.pack_into("<QQq", buf, 0x1C0 + 24, 0x108, 1027, 0x126)
        # .shstrtab at 0x200
        shstr = b"\x00.shstrtab\x00.dynstr\x00.dynsym\x00.rela.dyn\x00"
        buf[0x200 : 0x200 + len(shstr)] = shstr
        # Section headers at 0x240: 0=NULL, 1=.shstrtab, 2=.dynstr, 3=.dynsym, 4=.rela.dyn
        struct.pack_into("<IIQQQQIIQQ", buf, 0x240 + 64 * 1, 1, 3, 0, 0, 0x200, len(shstr), 0, 0, 1, 0)
        struct.pack_into("<IIQQQQIIQQ", buf, 0x240 + 64 * 2, 11, 3, 0, 0, 0x140, len(dynstr), 0, 0, 1, 0)
        struct.pack_into("<IIQQQQIIQQ", buf, 0x240 + 64 * 3, 19, 11, 0, 0, 0x180, 48, 2, 0, 8, 24)
        struct.pack_into("<IIQQQQIIQQ", buf, 0x240 + 64 * 4, 27, 4, 0, 0, 0x1C0, 48, 3, 0, 8, 24)

        table = prepare_assets.load_op_table_from_elf64(bytes(buf))
        self.assertEqual(table, {"HTA_OP_INPUT": 0, "HTA_OP_OUTPUT": 1})

    def test_inject_into_base_zip(self) -> None:
        self.assertEqual(
            prepare_assets.REQUIRED_BASE_ZIP_ENTRIES,
            frozenset(check_repo.ALLOWED_BASE_ZIP_ENTRIES),
        )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            base = root / "base.zip"
            out = root / "ready.zip"
            out2 = root / "ready2.zip"
            _write_valid_base_zip(base)
            assets = {
                "detv62_hta.qhta": b"QHTA1",
                "dpe30_image_encoder.qhta": b"QHTA2",
                "dpe30_fusion.qhta": b"QHTA3",
                "quest_dpe30_cpu.qbin": b"QBIN1",
            }
            prepare_assets.inject_into_base_zip(base, out, assets)
            with zipfile.ZipFile(out, "r") as zf:
                names = set(zf.namelist())
                for req in prepare_assets.REQUIRED_BASE_ZIP_ENTRIES:
                    self.assertIn(req, names)
                for k, v in assets.items():
                    arc = f"system/etc/pxr/handtracking/quest/{k}"
                    self.assertEqual(hashlib.sha256(zf.read(arc)).hexdigest(), hashlib.sha256(v).hexdigest())

            # Re-injecting over an existing 4-asset ready ZIP is allowed
            updated_assets = {k: v + b"_v2" for k, v in assets.items()}
            prepare_assets.inject_into_base_zip(out, out2, updated_assets)
            with zipfile.ZipFile(out2, "r") as zf:
                for k, v in updated_assets.items():
                    arc = f"system/etc/pxr/handtracking/quest/{k}"
                    self.assertEqual(zf.read(arc), v)

            # Incomplete 2-entry ZIP must be rejected on inject as well
            incomplete = root / "incomplete.zip"
            with zipfile.ZipFile(incomplete, "w") as zf:
                zf.writestr("module.prop", "id=pico_hand_enhance\n")
                zf.writestr("system/lib64/libHandTracking.so", b"\x7fELF")
            with self.assertRaisesRegex(ValueError, "missing required module entries"):
                prepare_assets.inject_into_base_zip(incomplete, root / "bad_out.zip", assets)

    def test_validate_base_zip(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)

            # Valid PicoHandEnhance base ZIP (all 10 required entries)
            good = root / "PicoHandEnhance-base-v1.0.0.zip"
            _write_valid_base_zip(good)
            prepare_assets.validate_base_zip(good)

            # Incomplete 2-entry ZIP must be rejected
            incomplete = root / "incomplete_two_entries.zip"
            with zipfile.ZipFile(incomplete, "w") as zf:
                zf.writestr("module.prop", "id=pico_hand_enhance\nversion=v1.0.0\n")
                zf.writestr("system/lib64/libHandTracking.so", b"\x7fELF")
            with self.assertRaisesRegex(ValueError, "missing required module entries"):
                prepare_assets.validate_base_zip(incomplete)

            # Missing file
            with self.assertRaises(FileNotFoundError):
                prepare_assets.validate_base_zip(root / "does_not_exist.zip")

            # Not a valid ZIP
            bad_zip = root / "not_a_zip.zip"
            bad_zip.write_bytes(b"plain text")
            with self.assertRaisesRegex(ValueError, "not a valid ZIP"):
                prepare_assets.validate_base_zip(bad_zip)

            # Quest OTA ZIP passed by mistake
            ota_zip = root / "quest2_ota.zip"
            with zipfile.ZipFile(ota_zip, "w") as zf:
                zf.writestr("payload.bin", b"CrAU")
            with self.assertRaisesRegex(ValueError, "--quest-ota"):
                prepare_assets.validate_base_zip(ota_zip)

            # Unrelated Magisk module ZIP
            other_mod = root / "other_module.zip"
            _write_valid_base_zip(other_mod, overrides={"module.prop": b"id=other_module\n"})
            with self.assertRaisesRegex(ValueError, "id=pico_hand_enhance"):
                prepare_assets.validate_base_zip(other_mod)

            # Missing libHandTracking.so
            missing_so = root / "missing_so.zip"
            _write_valid_base_zip(missing_so, omit={"system/lib64/libHandTracking.so"})
            with self.assertRaisesRegex(ValueError, "libHandTracking.so"):
                prepare_assets.validate_base_zip(missing_so)

            # Empty required entry
            empty_entry = root / "empty_entry.zip"
            _write_valid_base_zip(empty_entry, overrides={"customize.sh": b""})
            with self.assertRaisesRegex(ValueError, "empty required entries"):
                prepare_assets.validate_base_zip(empty_entry)

            # Duplicate entry
            dup_zip = root / "dup.zip"
            _write_valid_base_zip(dup_zip)
            with zipfile.ZipFile(dup_zip, "a") as zf:
                zf.writestr("customize.sh", b"duplicate\n")
            with self.assertRaisesRegex(ValueError, "duplicate ZIP entries"):
                prepare_assets.validate_base_zip(dup_zip)

            # Symlink entry rejected
            sym_zip = root / "symlink.zip"
            _write_valid_base_zip(sym_zip, omit={"service.sh"})
            with zipfile.ZipFile(sym_zip, "a") as zf:
                zi = zipfile.ZipInfo("service.sh")
                zi.create_system = 3
                zi.external_attr = (stat.S_IFLNK | 0o777) << 16
                zf.writestr(zi, b"/etc/passwd")
            with self.assertRaisesRegex(ValueError, "symlink"):
                prepare_assets.validate_base_zip(sym_zip)

            # Unexpected extra entry rejected
            unexpected = root / "unexpected.zip"
            _write_valid_base_zip(unexpected, extra={"evil.sh": b"echo hi\n"})
            with self.assertRaisesRegex(ValueError, "unexpected entries"):
                prepare_assets.validate_base_zip(unexpected)

            # Existing ready ZIP with subset of 4 quest asset targets is allowed
            ready_subset = root / "ready_subset.zip"
            _write_valid_base_zip(
                ready_subset,
                extra={"system/etc/pxr/handtracking/quest/detv62_hta.qhta": b"QHTA"},
            )
            prepare_assets.validate_base_zip(ready_subset)

    def test_select_adb_serial(self) -> None:
        # Single device selected automatically
        single = "List of devices attached\nDEVICE_ONLY_01\tdevice model:A8110 device:PICOA8110\n"
        self.assertEqual(prepare_assets.select_adb_serial(single), "DEVICE_ONLY_01")

        # Multiple devices: prefer PICO 4 Pro (model:A8110)
        multi_model = (
            "* daemon started successfully\n"
            "List of devices attached\n"
            "emulator-5554          device product:sdk_gphone model:Pixel_8 device:emu64\n"
            "USB_PICO_001           device product:A8110 model:A8110 device:PICOA8110 transport_id:2\n"
        )
        self.assertEqual(prepare_assets.select_adb_serial(multi_model), "USB_PICO_001")

        # Multiple devices: prefer PICO 4 / PICO 4 Pro (device:PICOA8110)
        multi_dev = (
            "List of devices attached\n"
            "OTHER_PHONE_01         device model:Pixel_8 device:shiba\n"
            "198.51.100.42:5555     device device:PICOA8110 transport_id:5\n"
        )
        self.assertEqual(prepare_assets.select_adb_serial(multi_dev), "198.51.100.42:5555")

        # Multiple devices: prefer PICO Neo 3 (model:A7H10 / device:PICOA7H10)
        multi_neo3_model = (
            "List of devices attached\n"
            "OTHER_PHONE_01         device model:Pixel_8 device:shiba\n"
            "USB_NEO3_001           device product:A7H10 model:A7H10 device:PICOA7H10 transport_id:3\n"
        )
        self.assertEqual(prepare_assets.select_adb_serial(multi_neo3_model), "USB_NEO3_001")

        multi_neo3_dev = (
            "List of devices attached\n"
            "OTHER_PHONE_01         device model:Pixel_8 device:shiba\n"
            "198.51.100.43:5555     device device:PICOA7H10 transport_id:6\n"
        )
        self.assertEqual(prepare_assets.select_adb_serial(multi_neo3_dev), "198.51.100.43:5555")

        # USB + wireless of PICO 4 Pro: prefer USB serial
        usb_and_tcp = (
            "List of devices attached\n"
            "198.51.100.42:5555     device product:A8110 model:A8110 device:PICOA8110 transport_id:2\n"
            "USB_PICO_001           device product:A8110 model:A8110 device:PICOA8110 transport_id:1\n"
        )
        self.assertEqual(prepare_assets.select_adb_serial(usb_and_tcp), "USB_PICO_001")

        # No online devices
        no_online = "List of devices attached\nUSB_PICO_001\tunauthorized\n"
        with self.assertRaisesRegex(RuntimeError, "--serial.*--pico-hta-so"):
            prepare_assets.select_adb_serial(no_online)

        # Ambiguous non-PICO devices
        ambig_other = (
            "List of devices attached\n"
            "PHONE_A\tdevice model:Pixel_7\n"
            "PHONE_B\tdevice model:Pixel_8\n"
        )
        with self.assertRaisesRegex(RuntimeError, "--serial.*--pico-hta-so"):
            prepare_assets.select_adb_serial(ambig_other)

        # Ambiguous multiple USB PICO devices
        ambig_pico = (
            "List of devices attached\n"
            "USB_PICO_001\tdevice model:A8110 device:PICOA8110\n"
            "USB_PICO_002\tdevice model:A8110 device:PICOA8110\n"
        )
        with self.assertRaisesRegex(RuntimeError, "--serial.*--pico-hta-so"):
            prepare_assets.select_adb_serial(ambig_pico)

    def test_pull_pico_hta_so_via_adb_fallbacks_and_missing_bin(self) -> None:
        fake_elf = b"\x7fELF\x02\x01\x01" + b"\x00" * 64

        # Missing adb executable
        with mock.patch("subprocess.run", side_effect=FileNotFoundError("adb")):
            with self.assertRaisesRegex(RuntimeError, "Platform-Tools.*--adb.*--pico-hta-so"):
                prepare_assets.pull_pico_hta_so_via_adb("adb", "USB_PICO_001")

        # Direct exec-out cat succeeds
        with mock.patch(
            "subprocess.run",
            return_value=subprocess.CompletedProcess(["adb"], 0, stdout=fake_elf, stderr=b""),
        ) as m_run:
            self.assertEqual(prepare_assets.pull_pico_hta_so_via_adb("adb", "USB_PICO_001"), fake_elf)
            self.assertEqual(m_run.call_count, 1)
            self.assertIn("exec-out", m_run.call_args.args[0])

        # Direct exec-out cat returns non-ELF -> falls back to su -c
        side_effects = [
            subprocess.CompletedProcess(["adb"], 1, stdout=b"cat: Permission denied", stderr=b""),
            subprocess.CompletedProcess(["adb"], 0, stdout=fake_elf, stderr=b""),
        ]
        with mock.patch("subprocess.run", side_effect=side_effects) as m_run:
            self.assertEqual(prepare_assets.pull_pico_hta_so_via_adb("adb", "USB_PICO_001"), fake_elf)
            self.assertEqual(m_run.call_count, 2)
            self.assertIn("su", m_run.call_args_list[1].args[0])

    def test_delta_ota_op_types_raise_friendly_error(self) -> None:
        dummy_src = prepare_assets.ByteRangeSource(0, lambda _o, _l: b"")
        for op_type in (4, 5, 7, 9, 10, 11, 12, 13):
            part = {
                "name": "odm",
                "new_size": 4096,
                "ops": [{"type": op_type, "data_offset": 0, "data_length": 0, "dst_extents": [(0, 1)]}],
            }
            lazy = prepare_assets.LazyOtaPartition(dummy_src, 0, 4096, part)
            with self.assertRaisesRegex(ValueError, r"full Quest 2 \(hollywood\) OTA ZIP.*delta"):
                lazy._decompress_op(0)

    def test_default_out_zip_path(self) -> None:
        self.assertEqual(
            prepare_assets.default_out_zip_path(Path("PicoHandEnhance-base-v1.0.0.zip")),
            Path("PicoHandEnhance-v1.0.0-ready.zip"),
        )
        self.assertEqual(
            prepare_assets.default_out_zip_path(Path("release/PicoHandEnhance-base-v2.1.0.zip")),
            Path("release/PicoHandEnhance-v2.1.0-ready.zip"),
        )
        self.assertEqual(
            prepare_assets.default_out_zip_path(Path("custom.zip")),
            Path("custom-ready.zip"),
        )

    def test_http_range_source_resilience(self) -> None:
        class _FakeResp:
            def __init__(self, status: int, headers: dict[str, str], body: bytes, final_url: str):
                self.status = status
                self.headers = headers
                self._body = body
                self._final_url = final_url
                self.read_limits: list[int] = []

            def geturl(self) -> str:
                return self._final_url

            def read(self, n: int = -1) -> bytes:
                self.read_limits.append(n)
                return self._body if n < 0 else self._body[:n]

            def __enter__(self) -> "_FakeResp":
                return self

            def __exit__(self, *_args) -> bool:
                return False

        # Reject text/html webpage URL
        html_resp = _FakeResp(200, {"Content-Type": "text/html; charset=utf-8"}, b"<html>", "https://example.test/page")
        with mock.patch("urllib.request.urlopen", return_value=html_resp):
            with self.assertRaisesRegex(RuntimeError, "HTML webpage.*--quest-ota"):
                prepare_assets.open_http_range_source("https://example.test/page")

        # Handle Content-Range: bytes 0-0/* without ValueError
        star_resp = _FakeResp(206, {"Content-Type": "application/zip", "Content-Range": "bytes 0-0/*"}, b"P", "https://example.test/ota.zip")
        with mock.patch("urllib.request.urlopen", return_value=star_resp):
            with self.assertRaisesRegex(RuntimeError, "known file size"):
                prepare_assets.open_http_range_source("https://example.test/ota.zip")

        # Wrap HTTP 403 cleanly with --quest-ota hint
        err_403 = urllib.error.HTTPError("https://example.test/ota.zip", 403, "Forbidden", {}, io.BytesIO(b""))
        with mock.patch("urllib.request.urlopen", side_effect=err_403):
            with self.assertRaisesRegex(RuntimeError, "HTTP 403.*--quest-ota"):
                prepare_assets.open_http_range_source("https://example.test/ota.zip")

        # Cache redirected URL & retry transient 503 and IncompleteRead
        seen_urls: list[str] = []
        good_range_resp = _FakeResp(
            206,
            {"Content-Type": "application/zip", "Content-Range": "bytes 2-5/10"},
            b"abcd",
            "https://cdn.example.test/final.zip",
        )
        responses = [
            _FakeResp(206, {"Content-Type": "application/zip", "Content-Range": "bytes 0-0/10"}, b"0", "https://cdn.example.test/final.zip"),
            urllib.error.HTTPError("https://cdn.example.test/final.zip", 503, "Unavailable", {}, io.BytesIO(b"")),
            http.client.IncompleteRead(b"ab", 2),
            good_range_resp,
        ]

        def _fake_urlopen(req, timeout=60):
            seen_urls.append(req.full_url)
            nxt = responses.pop(0)
            if isinstance(nxt, Exception):
                raise nxt
            return nxt

        with mock.patch("urllib.request.urlopen", side_effect=_fake_urlopen), mock.patch("time.sleep") as m_sleep:
            src = prepare_assets.open_http_range_source("https://example.test/redirect")
            self.assertEqual(src.size, 10)
            self.assertEqual(src.read_at(2, 4), b"abcd")
            self.assertEqual(good_range_resp.read_limits, [5])
            self.assertEqual(seen_urls[0], "https://example.test/redirect")
            self.assertEqual(seen_urls[1:], ["https://cdn.example.test/final.zip"] * 3)
            self.assertEqual([c.args[0] for c in m_sleep.call_args_list], [1, 2])

        # Reject mismatching Content-Range offset / end / total size
        bad_cr_cases = [
            "bytes 0-3/10",
            "bytes 2-6/10",
            "bytes 2-5/99",
            "",
        ]
        for bad_cr in bad_cr_cases:
            seq = [
                _FakeResp(206, {"Content-Type": "application/zip", "Content-Range": "bytes 0-0/10"}, b"0", "https://cdn.example.test/ota.zip"),
                _FakeResp(206, {"Content-Type": "application/zip", "Content-Range": bad_cr}, b"abcd", "https://cdn.example.test/ota.zip"),
            ]
            with mock.patch("urllib.request.urlopen", side_effect=lambda _req, timeout=60: seq.pop(0)):
                src = prepare_assets.open_http_range_source("https://cdn.example.test/ota.zip")
                with self.assertRaisesRegex(RuntimeError, "Unexpected Content-Range"):
                    src.read_at(2, 4)

        # Reject oversized response body without reading unbounded bytes
        oversized_resp = _FakeResp(
            206,
            {"Content-Type": "application/zip", "Content-Range": "bytes 2-5/10"},
            b"X" * 1024,
            "https://cdn.example.test/ota.zip",
        )
        seq_over = [
            _FakeResp(206, {"Content-Type": "application/zip", "Content-Range": "bytes 0-0/10"}, b"0", "https://cdn.example.test/ota.zip"),
            oversized_resp,
        ]
        with mock.patch("urllib.request.urlopen", side_effect=lambda _req, timeout=60: seq_over.pop(0)):
            src = prepare_assets.open_http_range_source("https://cdn.example.test/ota.zip")
            with self.assertRaisesRegex(RuntimeError, "exceeded expected length"):
                src.read_at(2, 4)
            self.assertEqual(oversized_resp.read_limits, [5])

    def test_find_payload_bin_with_fake_eocd_in_comment(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            zp = Path(td) / "ota_comment.zip"
            payload_data = b"CrAU" + b"\x00" * 120
            with zipfile.ZipFile(zp, "w", compression=zipfile.ZIP_STORED) as zf:
                zf.writestr("META-INF/com/android/metadata", b"ota-type=AB\n")
                zf.writestr("payload.bin", payload_data)
                # Embed a fake EOCD signature (including 22+ bytes with bogus comment_len) in the ZIP comment
                zf.comment = b"note " + b"PK\x05\x06" + b"\x00" * 16 + struct.pack("<H", 99) + b" trailing"

            src, fh = prepare_assets.open_local_range_source(zp)
            try:
                off, sz = prepare_assets.find_payload_bin_offset_in_zip(src)
                self.assertEqual(sz, len(payload_data))
                self.assertEqual(src.read_at(off, 4), b"CrAU")
            finally:
                fh.close()

    def test_output_input_path_alias_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ota = root / "ota.zip"
            base = root / "base.zip"
            hta = root / "libhta_hexagon_runtime.so"
            ota.write_bytes(b"ota")
            _write_valid_base_zip(base)
            hta.write_bytes(b"\x7fELF")

            # Direct helper checks
            with self.assertRaisesRegex(ValueError, "must not overwrite input path"):
                prepare_assets.validate_output_paths(base_zip=base, out_zip=ota, quest_ota=ota)
            with self.assertRaisesRegex(ValueError, "must not overwrite input path"):
                prepare_assets.validate_output_paths(base_zip=base, out_zip=base, quest_ota=ota)
            with self.assertRaisesRegex(ValueError, "must not overwrite input path"):
                prepare_assets.validate_output_paths(base_zip=base, out_zip=hta, pico_hta_so=hta)

            # --out-dir asset file aliasing an input path
            alias_dir = root / "out"
            alias_dir.mkdir()
            alias_input = alias_dir / "detv62_hta.qhta"
            alias_input.write_bytes(b"in")
            with self.assertRaisesRegex(ValueError, "must not overwrite input path"):
                prepare_assets.validate_output_paths(out_dir=alias_dir, quest_ota=alias_input)

            # CLI main() rejects --out-zip aliasing --quest-ota or --base-zip BEFORE any extraction
            with mock.patch.object(prepare_assets, "open_local_range_source") as m_open, mock.patch.object(
                prepare_assets, "pull_pico_hta_so_via_adb"
            ) as m_adb:
                with self.assertRaisesRegex(ValueError, "must not overwrite input path"):
                    prepare_assets.main(
                        ["--quest-ota", str(ota), "--base-zip", str(base), "--out-zip", str(ota)]
                    )
                with self.assertRaisesRegex(ValueError, "must not overwrite input path"):
                    prepare_assets.main(
                        ["--quest-ota", str(ota), "--base-zip", str(base), "--out-zip", str(base)]
                    )
                m_open.assert_not_called()
                m_adb.assert_not_called()

    def test_ext4_sparse_non_extent_and_indirect_limits(self) -> None:
        bs = 1024
        img = bytearray(6 * bs)
        # Superblock at offset 1024 (block 1)
        struct.pack_into("<I", img, 1024 + 0x18, 0)       # log_block_size = 0 -> 1024 B
        struct.pack_into("<I", img, 1024 + 0x28, 16)      # inodes_per_group = 16
        struct.pack_into("<H", img, 1024 + 0x38, 0xEF53)  # ext4 magic
        struct.pack_into("<I", img, 1024 + 0x4C, 1)       # rev_level = 1
        struct.pack_into("<H", img, 1024 + 0x58, 128)     # inode_size = 128
        # Group descriptor table at offset 2048 (block 2): inode_table_lo = block 3
        struct.pack_into("<I", img, 2048 + 8, 3)
        # Block 4: payload for direct block 0
        img[4 * bs : 5 * bs] = b"A" * bs

        # Inode 1 (index 0 at block 3): non-extent, 13,312 bytes (13 blocks), ptrs[0] = 4, ptrs[12] = 0 (sparse hole)
        ino1_off = 3 * bs
        struct.pack_into("<I", img, ino1_off + 4, 13312)
        struct.pack_into("<I", img, ino1_off + 0x28, 4)

        # Inode 2 (index 1 at block 3): non-extent with double-indirect ptrs[13] != 0
        ino2_off = 3 * bs + 128
        struct.pack_into("<I", img, ino2_off + 4, 4096)
        struct.pack_into("<I", img, ino2_off + 0x28 + 13 * 4, 5)

        # Inode 3 (index 2 at block 3): exceeds 64 MiB safety cap
        ino3_off = 3 * bs + 256
        struct.pack_into("<I", img, ino3_off + 4, 65 * 1024 * 1024)

        class _MemImage:
            def read(self, off: int, ln: int) -> bytes:
                return bytes(img[off : off + ln])

        fs = prepare_assets.ReadOnlyExt4(_MemImage())  # type: ignore[arg-type]
        sparse_data = fs._read_inode_data(1)
        self.assertEqual(len(sparse_data), 13312)
        self.assertEqual(sparse_data[:bs], b"A" * bs)
        self.assertEqual(sparse_data[bs:], b"\x00" * (13312 - bs))

        with self.assertRaises(NotImplementedError):
            fs._read_inode_data(2)

        with self.assertRaisesRegex(ValueError, "safety limit"):
            fs._read_inode_data(3)

    def test_ptl_transposed_tensor_strides(self) -> None:
        np = prepare_assets._require_numpy()

        # Build a pickle invoking torch._utils._rebuild_tensor_v2(storage, offset, size, stride, False, OrderedDict())
        class _FloatStorage:
            pass

        def _make_rebuild_pkl(offset: int, size: tuple[int, ...], stride: tuple[int, ...], numel: int) -> bytes:
            out = bytearray()
            out += b"\x80\x02"  # PROTO 2
            out += b"ctorch._utils\n_rebuild_tensor_v2\n"
            out += b"("  # MARK for args tuple
            # Persistent ID: ('storage', <FloatStorage>, '0', 'cpu', numel)
            out += b"("
            out += pickle.dumps("storage", protocol=2)[2:-1]
            out += b"ctorch\nFloatStorage\n"
            out += pickle.dumps("0", protocol=2)[2:-1]
            out += pickle.dumps("cpu", protocol=2)[2:-1]
            out += pickle.dumps(numel, protocol=2)[2:-1]
            out += b"tQ"  # TUPLE, BINPERSID
            out += pickle.dumps(offset, protocol=2)[2:-1]
            out += pickle.dumps(size, protocol=2)[2:-1]
            out += pickle.dumps(stride, protocol=2)[2:-1]
            out += b"\x89"  # NEWFALSE
            out += b"ccollections\nOrderedDict\n)R"
            out += b"tR."  # TUPLE, REDUCE, STOP
            return bytes(out)

        storage_arr = np.array([10.0, 20.0, 0.0, 1.0, 2.0, 3.0, 4.0, 5.0], dtype=np.float32)
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as zf:
            zf.writestr("archive/data/0", storage_arr.tobytes())
        buf.seek(0)

        with zipfile.ZipFile(buf, "r") as zf:
            # Transposed (3, 2) view with stride (1, 3) starting at offset=2 -> [[0, 3], [1, 4], [2, 5]]
            transposed_pkl = _make_rebuild_pkl(2, (3, 2), (1, 3), len(storage_arr))
            arr = prepare_assets._unpickle_ptl_numpy(transposed_pkl, zf, "archive/data/")
            expected = np.array([[0.0, 3.0], [1.0, 4.0], [2.0, 5.0]], dtype=np.float32)
            np.testing.assert_array_equal(arr, expected)

            # 0-d scalar tensor at offset=1 -> 20.0
            scalar_pkl = _make_rebuild_pkl(1, (), (), len(storage_arr))
            scalar = prepare_assets._unpickle_ptl_numpy(scalar_pkl, zf, "archive/data/")
            self.assertEqual(scalar.shape, ())
            self.assertEqual(float(scalar), 20.0)

            # Out-of-bounds strided view rejected
            oob_pkl = _make_rebuild_pkl(4, (3, 2), (1, 3), len(storage_arr))
            with self.assertRaisesRegex(ValueError, "out of storage bounds"):
                prepare_assets._unpickle_ptl_numpy(oob_pkl, zf, "archive/data/")

    def test_bounded_ota_decompression_and_bounds(self) -> None:
        # Valid bz2 / xz ops matching expected_len succeed; bombs exceeding expected_len fail
        block = b"Z" * 4096
        bomb = b"Z" * 8192
        for op_type, comp_ok, comp_bomb in (
            (1, bz2.compress(block), bz2.compress(bomb)),
            (8, lzma.compress(block), lzma.compress(bomb)),
        ):
            src_ok = prepare_assets.ByteRangeSource(len(comp_ok), lambda o, l, d=comp_ok: d[o : o + l])
            part_ok = {
                "name": "odm",
                "new_size": 4096,
                "ops": [{"type": op_type, "data_offset": 0, "data_length": len(comp_ok), "dst_extents": [(0, 1)]}],
            }
            lazy_ok = prepare_assets.LazyOtaPartition(src_ok, 0, 4096, part_ok, data_len=len(comp_ok))
            self.assertEqual(lazy_ok._decompress_op(0), block)

            src_bomb = prepare_assets.ByteRangeSource(len(comp_bomb), lambda o, l, d=comp_bomb: d[o : o + l])
            part_bomb = {
                "name": "odm",
                "new_size": 4096,
                "ops": [{"type": op_type, "data_offset": 0, "data_length": len(comp_bomb), "dst_extents": [(0, 1)]}],
            }
            lazy_bomb = prepare_assets.LazyOtaPartition(src_bomb, 0, 4096, part_bomb, data_len=len(comp_bomb))
            with self.assertRaisesRegex(ValueError, "exceeded expected|EOF"):
                lazy_bomb._decompress_op(0)

            # Out-of-bounds payload data_offset + data_length > data_len rejected
            lazy_oob = prepare_assets.LazyOtaPartition(src_ok, 0, 4096, part_ok, data_len=len(comp_ok) - 1)
            with self.assertRaisesRegex(ValueError, "exceeds payload.bin data bounds"):
                lazy_oob._decompress_op(0)

    def test_deferred_numpy_import_error(self) -> None:
        real_import = builtins.__import__

        def _block_numpy(name, *args, **kwargs):
            if name == "numpy":
                raise ImportError("No module named 'numpy'")
            return real_import(name, *args, **kwargs)

        with mock.patch.dict(sys.modules, {"numpy": None}), mock.patch.object(
            builtins, "__import__", side_effect=_block_numpy
        ):
            with self.assertRaisesRegex(RuntimeError, "pip install numpy"):
                prepare_assets._require_numpy()


class TestRepoBoundaries(unittest.TestCase):
    def test_repo_tree_and_metadata(self) -> None:
        self.assertEqual(check_repo.check_repo_tree(), [])
        self.assertEqual(check_repo.check_metadata_consistency(), [])

    def test_check_repo_rejects_all_quest_filenames(self) -> None:
        self.assertEqual(len(prepare_assets.EXPECTED_QUEST_FILES), 7)
        for rel in prepare_assets.EXPECTED_QUEST_FILES:
            fname = Path(rel).name
            fake_path = check_repo.REPO_ROOT / "leaked" / fname
            with mock.patch.object(check_repo, "list_repo_files", return_value=[fake_path]):
                errs = check_repo.check_repo_tree()
            self.assertTrue(
                errs,
                f"check_repo.check_repo_tree() must reject Quest runtime file {fname}",
            )
            self.assertTrue(any(fname in e for e in errs), f"Expected {fname} in errors: {errs}")


if __name__ == "__main__":
    unittest.main()
