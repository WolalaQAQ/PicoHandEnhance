#!/usr/bin/env python3
"""
Local asset preparation & module injection tool for PicoHandEnhance.

Zero PyTorch dependency (pure Python standard library + NumPy).
Never bundles or hardcodes any proprietary Meta/PICO binaries or download URLs.

Supported Quest 2 v2.10.0 (`hollywood`, build 52371960014500150) sources:
  --quest-dir <path>  Local extracted directory containing etc/handtracking/runtime/
                      (or the runtime/ directory itself)
  --quest-ota <path>  Local Quest 2 Android A/B OTA ZIP containing payload.bin
                      (reads only the needed ext4 blocks from the odm partition)
  --quest-url <url>   User-supplied direct HTTP(S) URL to a Quest 2 OTA ZIP
                      (uses HTTP Range requests to fetch only ~10-15 MB of odm blocks)

Supported PICO HTA opcode table sources (PICO 4 / PICO 4 Pro / PICO Neo 3):
  --pico-hta-so <path> Local copy of /vendor/lib64/libhta_hexagon_runtime.so
  (default)            Auto-pulls /vendor/lib64/libhta_hexagon_runtime.so from the
                       connected PICO headset via adb into a temporary file, parses
                       `hta_hexagon_nn_op_names`, and deletes the temp file immediately.

Outputs:
  - 4 runtime files: detv62_hta.qhta, dpe30_image_encoder.qhta, dpe30_fusion.qhta,
    quest_dpe30_cpu.qbin
  - Optionally injects all 4 files into a downloaded PicoHandEnhance-base-v*.zip
    to produce a ready-to-flash Magisk module ZIP (--base-zip / --out-zip).
"""

from __future__ import annotations

import argparse
import bz2
import hashlib
import http.client
import io
import json
import lzma
import os
import pickle
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zipfile
from collections import OrderedDict
from pathlib import Path
from typing import TYPE_CHECKING, Any, Callable

if TYPE_CHECKING:
    import numpy as np


def _require_numpy() -> Any:
    try:
        import numpy as np
    except ImportError as exc:
        raise RuntimeError(
            "Missing required Python package 'numpy'. Install it with: pip install numpy"
        ) from exc
    return np

QHTA_MAGIC = 0x41544851  # "QHTA"
QHTA_VERSION = 1

PADDING_MAP = {
    "HTA_NN_PAD_NA": 0,
    "HTA_NN_PAD_SAME": 1,
    "HTA_NN_PAD_VALID": 2,
    "HTA_NN_PAD_SAME_CAFFE": 5,
}

# Verified Quest 2 v2.10.0 (hollywood, build 52371960014500150) handtracking runtime SHA-256s
EXPECTED_QUEST_FILES: dict[str, str] = {
    "detection/DETV62.json": "187afb9bdb45ecaae1a24f097664cfca10a08e322c45313f23ca12bec12dd7c4",
    "detection/DETV62.bin": "a41366dfc3c9832982a6d7143f023361ca422913e682bac8eb59018797d22b51",
    "dpe/DPEV30MG.ptl": "028591fe66375dcdb42b0a969536d525e41db365ea58ac0dd05787a28eabf807",
    "microgesture/MGV30MG.ptl": "5d51f4492e2ad84b5f963d96410c68e22e83b40a6b552bca542763acbd19785d",
    "common/defaultfbx_L.msgpack": "b2bbddd2495ce8bad80f25e07cd2ffc630452d09da1bf384d144500e151b7422",
    "common/defaultfbx_R.msgpack": "baef26268d95901b78e7cc22d073685d4aff9b319aeea09a4b75bb5967c52fe8",
    "common/defaultfbx_restSkeletons.msgpack": "62ffffddcb08a13884c1a400ea64ecd9e0c42f010c3c5ec00fc0612470a259ce",
}


# ============================================================================
# 1. Pure-Python ELF64 reader for libhta_hexagon_runtime.so op table
# ============================================================================

def load_op_table_from_elf64(raw: bytes) -> dict[str, int]:
    """Read authoritative hta_hexagon_nn_op_names table from ELF64 libhta_hexagon_runtime.so."""
    if raw[:4] != b"\x7fELF" or raw[4] != 2 or raw[5] != 1:
        raise ValueError("Expected 64-bit little-endian ELF (libhta_hexagon_runtime.so)")

    e_phoff, e_shoff = struct.unpack_from("<QQ", raw, 32)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", raw, 54)

    segs: list[tuple[int, int, int]] = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type = struct.unpack_from("<I", raw, off)[0]
        if p_type == 1:  # PT_LOAD
            p_offset, p_vaddr, _p_paddr, p_filesz = struct.unpack_from("<QQQQ", raw, off + 8)
            segs.append((p_vaddr, p_filesz, p_offset))

    def v2o(va: int) -> int:
        for v, sz, o in segs:
            if v <= va < v + sz:
                return va - v + o
        raise ValueError(f"Virtual address 0x{va:x} not mapped in PT_LOAD")

    sections: list[dict[str, int]] = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_name, sh_type, _flags, sh_addr, sh_offset, sh_size, sh_link, _info, _align, sh_entsize = struct.unpack_from(
            "<IIQQQQIIQQ", raw, off
        )
        sections.append(
            {
                "name_off": sh_name,
                "type": sh_type,
                "addr": sh_addr,
                "offset": sh_offset,
                "size": sh_size,
                "link": sh_link,
                "entsize": sh_entsize,
            }
        )

    shstr = sections[e_shstrndx]
    shstr_bytes = raw[shstr["offset"] : shstr["offset"] + shstr["size"]]

    def sec_name(sec: dict[str, int]) -> str:
        s = sec["name_off"]
        e = shstr_bytes.find(b"\x00", s)
        return shstr_bytes[s:e].decode("ascii", errors="replace")

    by_name = {sec_name(s): s for s in sections}
    dynsym = by_name.get(".dynsym")
    if dynsym is None:
        raise ValueError("Missing .dynsym section in libhta_hexagon_runtime.so")
    dynstr = sections[dynsym["link"]]
    dynstr_bytes = raw[dynstr["offset"] : dynstr["offset"] + dynstr["size"]]

    rel_map: dict[int, int] = {}
    rela = by_name.get(".rela.dyn")
    if rela is not None:
        entsize = rela["entsize"] or 24
        for off in range(rela["offset"], rela["offset"] + rela["size"], entsize):
            r_offset, r_info, r_addend = struct.unpack_from("<QQq", raw, off)
            if (r_info & 0xFFFFFFFF) == 1027:  # R_AARCH64_RELATIVE
                rel_map[r_offset] = r_addend

    sym_va = None
    sym_sz = None
    entsize = dynsym["entsize"] or 24
    for off in range(dynsym["offset"], dynsym["offset"] + dynsym["size"], entsize):
        st_name, _info, _other, _shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", raw, off)
        end = dynstr_bytes.find(b"\x00", st_name)
        name = dynstr_bytes[st_name:end].decode("ascii", errors="replace")
        if name == "hta_hexagon_nn_op_names":
            sym_va, sym_sz = st_value, st_size
            break

    if sym_va is None or not sym_sz:
        raise ValueError("Symbol 'hta_hexagon_nn_op_names' not found in libhta_hexagon_runtime.so")

    table: dict[str, int] = {}
    for idx in range(sym_sz // 8):
        entry_va = sym_va + idx * 8
        str_va = rel_map.get(entry_va)
        if str_va is None:
            str_va = struct.unpack_from("<Q", raw, v2o(entry_va))[0]
        if str_va:
            off = v2o(str_va)
            end = raw.find(b"\x00", off)
            op_name = raw[off:end].decode("ascii")
            table["HTA_OP_" + op_name] = idx
    return table


def _is_elf64_le(data: bytes) -> bool:
    return len(data) >= 64 and data[:4] == b"\x7fELF" and data[4] == 2 and data[5] == 1


def _is_tcp_adb_serial(serial: str) -> bool:
    return ":" in serial or "._adb-tls-" in serial


def select_adb_serial(devices_output: str) -> str:
    online: list[tuple[str, dict[str, str]]] = []
    other: list[str] = []
    for raw_line in devices_output.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("*") or line.startswith("List of devices"):
            continue
        parts = line.split()
        if len(parts) < 2:
            continue
        serial, state = parts[0], parts[1]
        if state == "device":
            meta: dict[str, str] = {}
            for tok in parts[2:]:
                if ":" in tok:
                    k, v = tok.split(":", 1)
                    meta[k] = v
            online.append((serial, meta))
        else:
            other.append(f"{serial} ({state})")

    if not online:
        hint = f" Found non-ready entries: {', '.join(other)}." if other else ""
        raise RuntimeError(
            "No online ADB devices detected."
            f"{hint} Connect your PICO headset over ADB (accept the USB debugging prompt), "
            "specify --serial <id>, or pass --pico-hta-so <local_path>."
        )

    if len(online) == 1:
        return online[0][0]

    picos = [
        (s, m)
        for s, m in online
        if m.get("model") in {"A8110", "A7H10"}
        or m.get("device") in {"PICOA8110", "PICOA7H10"}
    ]
    if len(picos) == 1:
        return picos[0][0]
    if len(picos) > 1:
        usb_picos = [(s, m) for s, m in picos if not _is_tcp_adb_serial(s)]
        if len(usb_picos) == 1:
            return usb_picos[0][0]
        listed = ", ".join(s for s, _ in picos)
        raise RuntimeError(
            f"Multiple PICO ADB devices found ({listed}). "
            "Specify which device to use with --serial <id> or pass --pico-hta-so <local_path>."
        )

    listed = ", ".join(s for s, _ in online)
    raise RuntimeError(
        f"Multiple ADB devices connected ({listed}) and none identified as PICO 4 / PICO Neo 3 (A8110 / A7H10). "
        "Specify the target device with --serial <id> or pass --pico-hta-so <local_path>."
    )


def _run_adb(cmd: list[str], *, text: bool) -> subprocess.CompletedProcess[Any]:
    try:
        if text:
            return subprocess.run(
                cmd,
                text=True,
                encoding="utf-8",
                errors="replace",
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
            )
        return subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except FileNotFoundError as exc:
        raise RuntimeError(
            f"ADB executable not found ({cmd[0]!r}). "
            "Install Android Platform-Tools and add 'adb' to PATH, "
            "pass --adb <path/to/adb>, or pass --pico-hta-so <local_path>."
        ) from exc


def pull_pico_hta_so_via_adb(adb_bin: str, serial: str | None) -> bytes:
    remote_so = "/vendor/lib64/libhta_hexagon_runtime.so"
    if not serial:
        dev_res = _run_adb([adb_bin, "devices", "-l"], text=True)
        if dev_res.returncode != 0:
            raise RuntimeError(
                f"Failed to list ADB devices:\n{dev_res.stdout}\n"
                "Check your ADB connection, pass --serial <id>, or pass --pico-hta-so <local_path>."
            )
        serial = select_adb_serial(dev_res.stdout)

    cmd_base = [adb_bin, "-s", serial]

    # 1. Prefer exec-out cat to avoid Windows non-ASCII %TEMP% path issues with `adb pull`
    res_cat = _run_adb(cmd_base + ["exec-out", "cat", remote_so], text=False)
    if res_cat.returncode == 0 and _is_elf64_le(res_cat.stdout):
        return res_cat.stdout

    # 2. Retry with root via su -c if direct shell read is restricted
    res_su = _run_adb(cmd_base + ["exec-out", "su", "-c", f"cat {remote_so}"], text=False)
    if res_su.returncode == 0 and _is_elf64_le(res_su.stdout):
        return res_su.stdout

    # 3. Fallback to adb pull into a temporary file
    with tempfile.NamedTemporaryFile(prefix="phe_hta_", suffix=".so", delete=False) as tf:
        tmp_so = Path(tf.name)
    try:
        res_pull = _run_adb(cmd_base + ["pull", remote_so, str(tmp_so)], text=True)
        if res_pull.returncode == 0:
            data = tmp_so.read_bytes()
            if _is_elf64_le(data):
                return data
        detail = (
            (res_pull.stdout or "").strip()
            or res_su.stderr.decode("utf-8", errors="replace").strip()
            or res_cat.stderr.decode("utf-8", errors="replace").strip()
            or "Retrieved file was not a valid 64-bit little-endian ELF binary."
        )
        raise RuntimeError(
            f"Failed to read {remote_so} via adb (serial={serial}):\n{detail}\n"
            "Connect your PICO headset over ADB (use --serial if multiple devices are attached) "
            "or pass --pico-hta-so <local_path>."
        )
    finally:
        tmp_so.unlink(missing_ok=True)


# ============================================================================
# 2. Pure-Python Random-Access Range Reader (Local File or HTTP Range URL)
# ============================================================================

class ByteRangeSource:
    def __init__(self, size: int, read_fn: Callable[[int, int], bytes]):
        self.size = size
        self._read_fn = read_fn
        self.bytes_fetched = 0

    def read_at(self, offset: int, length: int) -> bytes:
        if offset < 0 or length < 0 or offset + length > self.size:
            raise EOFError(f"Out-of-bounds read offset={offset} length={length} size={self.size}")
        if length == 0:
            return b""
        data = self._read_fn(offset, length)
        if len(data) != length:
            raise EOFError(f"Short read at {offset}: wanted {length}, got {len(data)}")
        self.bytes_fetched += length
        return data


def open_local_range_source(path: Path) -> tuple[ByteRangeSource, Any]:
    f = open(path, "rb")
    size = path.stat().st_size

    def _read(off: int, ln: int) -> bytes:
        f.seek(off)
        return f.read(ln)

    return ByteRangeSource(size, _read), f


HTTP_USER_AGENT = (
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"
)
RETRYABLE_HTTP_STATUS = frozenset({429, 500, 502, 503, 504})
DELTA_OTA_OP_TYPES = frozenset({4, 5, 7, 9, 10, 11, 12, 13})
MAX_OTA_MANIFEST_SIZE = 32 * 1024 * 1024
MAX_OTA_OP_DECOMPRESSED_SIZE = 64 * 1024 * 1024
MAX_EXT4_FILE_SIZE = 64 * 1024 * 1024


def _http_range_request(
    url: str,
    range_header: str,
    timeout: int,
    *,
    expected_len: int | None = None,
    expected_content_range: str | None = None,
    read_body: bool = True,
    max_attempts: int = 3,
) -> tuple[int, Any, str, bytes]:
    headers = {"User-Agent": HTTP_USER_AGENT, "Range": range_header}
    last_exc: Exception | None = None
    for attempt in range(max_attempts):
        req = urllib.request.Request(url, headers=headers, method="GET")
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                status = getattr(resp, "status", 200)
                ctype = (resp.headers.get("Content-Type") or "").split(";", 1)[0].strip().lower()
                if ctype.startswith("text/html"):
                    raise RuntimeError(
                        f"URL returned an HTML webpage (Content-Type: {ctype}) instead of a direct .zip download link. "
                        "Paste the direct .zip URL, or download the full Quest 2 OTA ZIP in a browser and pass --quest-ota."
                    )
                final_url = resp.geturl() or url
                if not read_body or status != 206:
                    return status, resp.headers, final_url, b""
                if expected_content_range is not None:
                    got_cr = (resp.headers.get("Content-Range") or "").strip()
                    if got_cr != expected_content_range:
                        raise RuntimeError(
                            f"Unexpected Content-Range header for {range_header}: "
                            f"got {got_cr!r}, expected {expected_content_range!r}. "
                            "Download the full Quest 2 OTA ZIP in a browser and pass --quest-ota instead."
                        )
                if expected_len is not None:
                    data = resp.read(expected_len + 1)
                    if len(data) < expected_len:
                        raise http.client.IncompleteRead(data, expected_len - len(data))
                    if len(data) > expected_len:
                        raise RuntimeError(
                            f"HTTP Range response for {range_header} exceeded expected length {expected_len} bytes. "
                            "Download the full Quest 2 OTA ZIP in a browser and pass --quest-ota instead."
                        )
                else:
                    data = resp.read()
                return status, resp.headers, final_url, data
        except urllib.error.HTTPError as exc:
            if exc.code in RETRYABLE_HTTP_STATUS:
                last_exc = exc
            elif exc.code in (403, 404):
                raise RuntimeError(
                    f"HTTP {exc.code} ({exc.reason}) while fetching Quest OTA URL. "
                    "The host may require browser access or the link may have expired; "
                    "download the full Quest 2 OTA ZIP in a browser and pass --quest-ota instead."
                ) from exc
            else:
                raise RuntimeError(
                    f"HTTP {exc.code} ({exc.reason}) while fetching Quest OTA URL. "
                    "Download the full Quest 2 OTA ZIP in a browser and pass --quest-ota instead."
                ) from exc
        except (urllib.error.URLError, TimeoutError, http.client.IncompleteRead) as exc:
            last_exc = exc

        if attempt + 1 < max_attempts:
            time.sleep(1 << attempt)

    raise RuntimeError(
        f"Failed HTTP Range request ({range_header}) after {max_attempts} attempts: {last_exc}. "
        "Download the full Quest 2 OTA ZIP in a browser and pass --quest-ota instead."
    ) from last_exc


def open_http_range_source(url: str, timeout: int = 60) -> ByteRangeSource:
    status, resp_headers, resolved_url, _ = _http_range_request(
        url, "bytes=0-0", timeout, read_body=False
    )
    cr = (resp_headers.get("Content-Range") or "").strip()
    total_str = cr.rsplit("/", 1)[1].strip() if "/" in cr else ""
    if status == 206 and cr.startswith("bytes 0-0/") and total_str.isdigit() and int(total_str) > 0:
        size = int(total_str)
    else:
        raise RuntimeError(
            f"Remote server does not support HTTP Range requests with a known file size "
            f"(status={status}, Content-Range={cr!r}). "
            "Download the full Quest 2 OTA ZIP in a browser and pass --quest-ota instead."
        )

    def _read(off: int, ln: int) -> bytes:
        expected_cr = f"bytes {off}-{off + ln - 1}/{size}"
        st, hdrs, _u, data = _http_range_request(
            resolved_url,
            f"bytes={off}-{off + ln - 1}",
            timeout,
            expected_len=ln,
            expected_content_range=expected_cr,
        )
        if st != 206:
            raise RuntimeError(
                f"Expected HTTP 206 Partial Content for range {off}-{off + ln - 1} (got HTTP {st}). "
                "Download the full Quest 2 OTA ZIP in a browser and pass --quest-ota instead."
            )
        got_cr = (hdrs.get("Content-Range") or "").strip()
        if got_cr != expected_cr:
            raise RuntimeError(
                f"Unexpected Content-Range header for range {off}-{off + ln - 1}: "
                f"got {got_cr!r}, expected {expected_cr!r}. "
                "Download the full Quest 2 OTA ZIP in a browser and pass --quest-ota instead."
            )
        if len(data) != ln:
            raise RuntimeError(
                f"Unexpected response length for range {off}-{off + ln - 1}: "
                f"got {len(data)}, expected {ln}."
            )
        return data

    return ByteRangeSource(size, _read)


def find_payload_bin_offset_in_zip(src: ByteRangeSource) -> tuple[int, int]:
    """Locate uncompressed `payload.bin` (data_offset, file_size) inside a ZIP using tail reads only."""
    tail_len = min(src.size, 65536 + 22)
    tail_off = src.size - tail_len
    tail = src.read_at(tail_off, tail_len)
    eocd_pos = -1
    search_end = len(tail)
    while True:
        cand = tail.rfind(b"PK\x05\x06", 0, search_end)
        if cand < 0:
            break
        if cand + 22 <= len(tail):
            comment_len = struct.unpack_from("<H", tail, cand + 20)[0]
            if cand + 22 + comment_len == len(tail):
                eocd_pos = cand
                break
        search_end = cand
    if eocd_pos < 0:
        raise ValueError("Not a valid ZIP archive (EOCD signature not found)")

    eocd_abs = tail_off + eocd_pos
    cd_size, cd_offset = struct.unpack_from("<II", tail, eocd_pos + 12)
    if cd_offset == 0xFFFFFFFF or cd_size == 0xFFFFFFFF:
        # ZIP64 End of Central Directory Locator sits 20 bytes before EOCD
        if eocd_abs < 20:
            raise ValueError("Invalid ZIP64 EOCD Locator offset")
        loc = src.read_at(eocd_abs - 20, 20)
        if loc[:4] != b"PK\x06\x07":
            raise ValueError("Invalid ZIP64 EOCD Locator signature")
        z64_off = struct.unpack_from("<Q", loc, 8)[0]
        z64 = src.read_at(z64_off, 56)
        if z64[:4] != b"PK\x06\x06":
            raise ValueError("Invalid ZIP64 EOCD record")
        cd_size, cd_offset = struct.unpack_from("<QQ", z64, 40)

    cd = src.read_at(cd_offset, cd_size)
    pos = 0
    while pos + 46 <= len(cd):
        if cd[pos : pos + 4] != b"PK\x01\x02":
            break
        comp_method, _t, _d, _crc, comp_sz, uncomp_sz, fn_len, ex_len, cm_len = struct.unpack_from(
            "<HHHIIIHHH", cd, pos + 10
        )
        # Re-read local_header_offset at pos + 42
        local_hdr_off = struct.unpack_from("<I", cd, pos + 42)[0]
        name = cd[pos + 46 : pos + 46 + fn_len].decode("utf-8", errors="replace")
        extra = cd[pos + 46 + fn_len : pos + 46 + fn_len + ex_len]

        # Handle ZIP64 extended info if needed
        if uncomp_sz == 0xFFFFFFFF or comp_sz == 0xFFFFFFFF or local_hdr_off == 0xFFFFFFFF:
            ep = 0
            while ep + 4 <= len(extra):
                hid, hsz = struct.unpack_from("<HH", extra, ep)
                if hid == 0x0001:
                    fp = ep + 4
                    if uncomp_sz == 0xFFFFFFFF:
                        uncomp_sz = struct.unpack_from("<Q", extra, fp)[0]
                        fp += 8
                    if comp_sz == 0xFFFFFFFF:
                        comp_sz = struct.unpack_from("<Q", extra, fp)[0]
                        fp += 8
                    if local_hdr_off == 0xFFFFFFFF:
                        local_hdr_off = struct.unpack_from("<Q", extra, fp)[0]
                    break
                ep += 4 + hsz

        if name == "payload.bin":
            if comp_method != 0:
                raise ValueError(f"Expected uncompressed (ZIP_STORED) payload.bin, got method={comp_method}")
            lh = src.read_at(local_hdr_off, 30)
            if lh[:4] != b"PK\x03\x04":
                raise ValueError("Invalid local file header for payload.bin")
            l_fn, l_ex = struct.unpack_from("<HH", lh, 26)
            return local_hdr_off + 30 + l_fn + l_ex, uncomp_sz

        pos += 46 + fn_len + ex_len + cm_len

    raise FileNotFoundError("payload.bin not found inside OTA ZIP archive")


# ============================================================================
# 3. Pure-Python Android A/B OTA payload.bin + Lazy Ext4 Reader
# ============================================================================

def _read_varint(buf: bytes, pos: int) -> tuple[int, int]:
    val, shift = 0, 0
    while True:
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if not (b & 0x80):
            return val, pos
        shift += 7


def _iter_pb_fields(buf: bytes):
    pos, n = 0, len(buf)
    while pos < n:
        tag, pos = _read_varint(buf, pos)
        fno, wt = tag >> 3, tag & 7
        if wt == 0:
            val, pos = _read_varint(buf, pos)
        elif wt == 1:
            val = struct.unpack_from("<Q", buf, pos)[0]
            pos += 8
        elif wt == 2:
            ln, pos = _read_varint(buf, pos)
            val = buf[pos : pos + ln]
            pos += ln
        elif wt == 5:
            val = struct.unpack_from("<I", buf, pos)[0]
            pos += 4
        else:
            raise ValueError(f"Unsupported protobuf wire type {wt}")
        yield fno, wt, val


def _parse_ota_manifest(buf: bytes) -> tuple[int, list[dict[str, Any]]]:
    block_size = 4096
    partitions: list[dict[str, Any]] = []
    for fno, _wt, val in _iter_pb_fields(buf):
        if fno == 3:
            block_size = val
        elif fno == 13:
            part: dict[str, Any] = {"name": "", "new_size": 0, "ops": []}
            for pf, _pwt, pv in _iter_pb_fields(val):
                if pf == 1:
                    part["name"] = pv.decode("utf-8")
                elif pf == 7:
                    for sf, _swt, sv in _iter_pb_fields(pv):
                        if sf == 1:
                            part["new_size"] = sv
                elif pf == 8:
                    op: dict[str, Any] = {"type": 0, "data_offset": 0, "data_length": 0, "dst_extents": []}
                    for of, _owt, ov in _iter_pb_fields(pv):
                        if of == 1:
                            op["type"] = ov
                        elif of == 2:
                            op["data_offset"] = ov
                        elif of == 3:
                            op["data_length"] = ov
                        elif of == 6:
                            sb, nb = 0, 0
                            for ef, _ewt, ev in _iter_pb_fields(ov):
                                if ef == 1:
                                    sb = ev
                                elif ef == 2:
                                    nb = ev
                            op["dst_extents"].append((sb, nb))
                    part["ops"].append(op)
            partitions.append(part)
    return block_size, partitions


class LazyOtaPartition:
    """Block-addressed view of a single partition in payload.bin; decompresses ops lazily on demand."""

    def __init__(
        self,
        src: ByteRangeSource,
        data_base: int,
        block_size: int,
        partition: dict[str, Any],
        *,
        data_len: int | None = None,
    ):
        self.src = src
        self.data_base = data_base
        self.data_len = data_len
        self.block_size = block_size
        self.size = int(partition["new_size"])
        self.ops: list[dict[str, Any]] = partition["ops"]
        self._op_cache: dict[int, bytes] = {}
        # Map each destination block range (start_blk, end_blk) -> (op_index, byte_offset_in_op)
        self._extents: list[tuple[int, int, int, int]] = []
        for op_idx, op in enumerate(self.ops):
            op_byte_pos = 0
            for sb, nb in op["dst_extents"]:
                self._extents.append((sb, sb + nb, op_idx, op_byte_pos))
                op_byte_pos += nb * block_size
        self._extents.sort(key=lambda x: x[0])

    def _decompress_op(self, op_idx: int) -> bytes:
        cached = self._op_cache.get(op_idx)
        if cached is not None:
            return cached
        op = self.ops[op_idx]
        t = op["type"]
        if t in DELTA_OTA_OP_TYPES:
            raise ValueError(
                f"Incremental/delta OTA install op type {t} is not supported. "
                "A full Quest 2 (hollywood) OTA ZIP is required, not an incremental delta update."
            )
        expected_len = sum(nb for _, nb in op["dst_extents"]) * self.block_size
        if expected_len < 0 or expected_len > MAX_OTA_OP_DECOMPRESSED_SIZE:
            raise ValueError(
                f"OTA op {op_idx} decompressed size {expected_len} exceeds safety limit "
                f"({MAX_OTA_OP_DECOMPRESSED_SIZE} bytes)"
            )
        if t == 6:  # ZERO
            dec = b"\x00" * expected_len
        else:
            data_off = op["data_offset"]
            data_len = op["data_length"]
            if data_off < 0 or data_len < 0:
                raise ValueError(
                    f"OTA op {op_idx} has invalid negative data range: offset={data_off}, length={data_len}"
                )
            if self.data_len is not None and data_off + data_len > self.data_len:
                raise ValueError(
                    f"OTA op {op_idx} data range [{data_off}, {data_off + data_len}) "
                    f"exceeds payload.bin data bounds ({self.data_len} bytes)"
                )
            if data_len > MAX_OTA_OP_DECOMPRESSED_SIZE:
                raise ValueError(
                    f"OTA op {op_idx} data length {data_len} exceeds safety limit "
                    f"({MAX_OTA_OP_DECOMPRESSED_SIZE} bytes)"
                )
            raw = self.src.read_at(self.data_base + data_off, data_len)
            if t == 0:  # REPLACE
                if len(raw) != expected_len:
                    raise ValueError(
                        f"OTA REPLACE op {op_idx} length mismatch: got {len(raw)} bytes, expected {expected_len}"
                    )
                dec = raw
            elif t in (1, 8):  # REPLACE_BZ / REPLACE_XZ
                decomp = bz2.BZ2Decompressor() if t == 1 else lzma.LZMADecompressor()
                dec = decomp.decompress(raw, max_length=expected_len)
                if not decomp.eof:
                    extra = decomp.decompress(b"", max_length=1)
                    if extra or not decomp.eof:
                        raise ValueError(
                            f"OTA op {op_idx} decompressed output exceeded expected {expected_len} bytes "
                            "or did not reach stream EOF"
                        )
                if len(dec) != expected_len:
                    raise ValueError(
                        f"OTA op {op_idx} decompressed size mismatch: got {len(dec)} bytes, expected {expected_len}"
                    )
            else:
                raise ValueError(f"Unsupported OTA install op type {t}")
        self._op_cache[op_idx] = dec
        return dec

    def _find_extent(self, blk: int) -> tuple[int, int, int, int] | None:
        lo, hi = 0, len(self._extents) - 1
        while lo <= hi:
            mid = (lo + hi) // 2
            sb, eb, oi, bo = self._extents[mid]
            if blk < sb:
                hi = mid - 1
            elif blk >= eb:
                lo = mid + 1
            else:
                return (sb, eb, oi, bo)
        return None

    def read(self, offset: int, length: int) -> bytes:
        out = bytearray()
        rem = length
        cur = offset
        bs = self.block_size
        while rem > 0:
            blk = cur // bs
            in_blk = cur % bs
            ext = self._find_extent(blk)
            if ext is None:
                take = min(rem, bs - in_blk)
                out.extend(b"\x00" * take)
            else:
                sb, eb, op_idx, op_byte_off = ext
                dec = self._decompress_op(op_idx)
                avail_blks = eb - blk
                take = min(rem, avail_blks * bs - in_blk)
                start_in_op = op_byte_off + (blk - sb) * bs + in_blk
                out.extend(dec[start_in_op : start_in_op + take])
            cur += take
            rem -= take
        return bytes(out)


class ReadOnlyExt4:
    """Minimal read-only ext4 file reader (extents + direct/indirect blocks) over LazyOtaPartition."""

    def __init__(self, image: LazyOtaPartition):
        self.img = image
        sb = image.read(1024, 1024)
        magic = struct.unpack_from("<H", sb, 0x38)[0]
        if magic != 0xEF53:
            raise ValueError(f"Expected ext4 filesystem (magic 0xef53), got 0x{magic:04x}")
        log_bs = struct.unpack_from("<I", sb, 0x18)[0]
        self.block_size = 1024 << log_bs
        self.inodes_per_group = struct.unpack_from("<I", sb, 0x28)[0]
        self.rev_level = struct.unpack_from("<I", sb, 0x4C)[0]
        self.inode_size = struct.unpack_from("<H", sb, 0x58)[0] if self.rev_level >= 1 else 128
        self.feature_incompat = struct.unpack_from("<I", sb, 0x60)[0]
        self.desc_size = struct.unpack_from("<H", sb, 0xFE)[0] if (self.feature_incompat & 0x80) else 32
        if self.desc_size < 32:
            self.desc_size = 32
        self.gdt_offset = 2048 if self.block_size == 1024 else self.block_size

    def _read_inode(self, ino: int) -> bytes:
        group = (ino - 1) // self.inodes_per_group
        index = (ino - 1) % self.inodes_per_group
        gd = self.img.read(self.gdt_offset + group * self.desc_size, self.desc_size)
        inode_table_lo = struct.unpack_from("<I", gd, 8)[0]
        inode_table_hi = struct.unpack_from("<I", gd, 40)[0] if self.desc_size >= 64 else 0
        inode_table_blk = (inode_table_hi << 32) | inode_table_lo
        return self.img.read(inode_table_blk * self.block_size + index * self.inode_size, self.inode_size)

    def _collect_extents(self, node: bytes) -> list[tuple[int, int, int]]:
        eh_magic, eh_entries, _eh_max, eh_depth = struct.unpack_from("<HHHH", node, 0)
        if eh_magic != 0xF30A:
            raise ValueError(f"Bad ext4 extent magic: 0x{eh_magic:04x}")
        result: list[tuple[int, int, int]] = []
        if eh_depth == 0:
            for i in range(eh_entries):
                ee_block, ee_len, ee_start_hi, ee_start_lo = struct.unpack_from("<IHHI", node, 12 + i * 12)
                if ee_len > 32768:  # uninitialized extent
                    continue
                phys = (ee_start_hi << 32) | ee_start_lo
                result.append((ee_block, ee_len, phys))
        else:
            for i in range(eh_entries):
                _ei_block, ei_leaf_lo, ei_leaf_hi = struct.unpack_from("<IIH", node, 12 + i * 12)
                child_blk = (ei_leaf_hi << 32) | ei_leaf_lo
                child = self.img.read(child_blk * self.block_size, self.block_size)
                result.extend(self._collect_extents(child))
        return result

    def _read_inode_data(self, ino: int) -> bytes:
        raw = self._read_inode(ino)
        size_lo = struct.unpack_from("<I", raw, 4)[0]
        size_hi = struct.unpack_from("<I", raw, 0x6C)[0]
        file_size = (size_hi << 32) | size_lo
        flags = struct.unpack_from("<I", raw, 0x20)[0]
        i_block = raw[0x28 : 0x28 + 60]

        if file_size == 0:
            return b""
        if file_size > MAX_EXT4_FILE_SIZE:
            raise ValueError(
                f"ext4 inode {ino} size {file_size} exceeds safety limit ({MAX_EXT4_FILE_SIZE} bytes)"
            )

        if flags & 0x80000:  # EXT4_EXTENTS_FL
            exts = self._collect_extents(i_block)
            out = bytearray(file_size)
            bs = self.block_size
            for log_blk, num_blks, phys_blk in exts:
                dst_off = log_blk * bs
                if dst_off >= file_size:
                    continue
                nbytes = min(num_blks * bs, file_size - dst_off)
                out[dst_off : dst_off + nbytes] = self.img.read(phys_blk * bs, nbytes)
            return bytes(out)

        # Direct + single indirect fallback
        bs = self.block_size
        ptrs = list(struct.unpack_from("<15I", i_block, 0))
        if ptrs[13] or ptrs[14]:
            raise NotImplementedError("Double/triple-indirect ext4 blocks are not supported")
        total_blks = (file_size + bs - 1) // bs
        max_single_indirect_blks = 12 + bs // 4
        if total_blks > max_single_indirect_blks:
            raise NotImplementedError(
                f"ext4 file requires {total_blks} blocks (max single-indirect is {max_single_indirect_blks})"
            )
        blocks: list[int] = ptrs[: min(12, total_blks)]
        if total_blks > 12:
            needed_ind = total_blks - 12
            if ptrs[12] == 0:
                blocks.extend([0] * needed_ind)
            else:
                ind = self.img.read(ptrs[12] * bs, bs)
                ind_ptrs = struct.unpack_from(f"<{bs // 4}I", ind, 0)
                blocks.extend(ind_ptrs[:needed_ind])

        out = bytearray()
        rem = file_size
        for blk in blocks:
            take = min(rem, bs)
            out.extend(self.img.read(blk * bs, take) if blk else b"\x00" * take)
            rem -= take
        if len(out) != file_size:
            raise ValueError(f"Short ext4 inode read: got {len(out)} bytes, expected {file_size}")
        return bytes(out)

    def _list_dir(self, ino: int) -> dict[str, int]:
        data = self._read_inode_data(ino)
        entries: dict[str, int] = {}
        pos, n = 0, len(data)
        while pos + 8 <= n:
            e_ino, rec_len, name_len, _ft = struct.unpack_from("<IHBB", data, pos)
            if rec_len < 8:
                break
            if e_ino != 0 and name_len > 0:
                name = data[pos + 8 : pos + 8 + name_len].decode("utf-8", errors="replace")
                entries[name] = e_ino
            pos += rec_len
        return entries

    def read_file(self, rel_path: str) -> bytes:
        ino = 2  # ext4 root directory inode
        for part in [p for p in rel_path.strip("/").split("/") if p]:
            children = self._list_dir(ino)
            if part not in children:
                raise FileNotFoundError(f"Path '{rel_path}' not found in ext4 image (missing '{part}')")
            ino = children[part]
        return self._read_inode_data(ino)


def load_quest_files_from_ota_source(src: ByteRangeSource) -> dict[str, bytes]:
    payload_off, payload_sz = find_payload_bin_offset_in_zip(src)
    if payload_sz < 24:
        raise ValueError(f"payload.bin too small ({payload_sz} bytes)")
    hdr = src.read_at(payload_off, 24)
    if hdr[:4] != b"CrAU":
        raise ValueError(f"Invalid payload.bin magic: {hdr[:4]!r}")
    _ver, manifest_sz, meta_sig_sz = struct.unpack(">QQI", hdr[4:24])
    if manifest_sz > MAX_OTA_MANIFEST_SIZE:
        raise ValueError(
            f"OTA manifest size {manifest_sz} exceeds safety limit ({MAX_OTA_MANIFEST_SIZE} bytes)"
        )
    if 24 + manifest_sz + meta_sig_sz > payload_sz:
        raise ValueError(
            f"OTA manifest/signature header ({24 + manifest_sz + meta_sig_sz} bytes) "
            f"exceeds payload.bin size ({payload_sz} bytes)"
        )
    manifest_bytes = src.read_at(payload_off + 24, manifest_sz)
    data_base = payload_off + 24 + manifest_sz + meta_sig_sz
    payload_data_len = (payload_off + payload_sz) - data_base
    block_size, parts = _parse_ota_manifest(manifest_bytes)

    odm = next((p for p in parts if p["name"] == "odm"), None)
    if odm is None:
        raise RuntimeError(f"'odm' partition not found in OTA manifest (found: {[p['name'] for p in parts]})")

    lazy_odm = LazyOtaPartition(src, data_base, block_size, odm, data_len=payload_data_len)
    fs = ReadOnlyExt4(lazy_odm)
    files: dict[str, bytes] = {}
    total = len(EXPECTED_QUEST_FILES)
    for idx, rel in enumerate(EXPECTED_QUEST_FILES, 1):
        print(f"  [{idx}/{total}] {rel} ...", flush=True)
        files[rel] = fs.read_file(f"etc/handtracking/runtime/{rel}")
    return files


def load_quest_files_from_dir(quest_dir: Path) -> dict[str, bytes]:
    candidates = [
        quest_dir,
        quest_dir / "etc" / "handtracking" / "runtime",
        quest_dir / "odm" / "etc" / "handtracking" / "runtime",
    ]
    base = next((c for c in candidates if (c / "detection" / "DETV62.json").is_file()), None)
    if base is None:
        raise FileNotFoundError(
            f"Could not find detection/DETV62.json under {quest_dir} "
            "(expected Quest 2 runtime/ or odm/ directory)."
        )
    return {rel: (base / rel).read_bytes() for rel in EXPECTED_QUEST_FILES}


# ============================================================================
# 4. Pure-Python MsgPack Decoder + Zero-PyTorch PTL Unpickler
# ============================================================================

class MsgPackReader:
    def __init__(self, data: bytes):
        self.data = data
        self.pos = 0
        self.n = len(data)

    def _read(self, n: int) -> bytes:
        res = self.data[self.pos : self.pos + n]
        if len(res) != n:
            raise EOFError(f"Unexpected MsgPack EOF at {self.pos}")
        self.pos += n
        return res

    def unpack(self) -> Any:
        b = self._read(1)[0]
        if b <= 0x7F:
            return b
        if b >= 0xE0:
            return b - 0x100
        if 0x80 <= b <= 0x8F:
            return self._map(b & 0x0F)
        if 0x90 <= b <= 0x9F:
            return self._arr(b & 0x0F)
        if 0xA0 <= b <= 0xBF:
            return self._str(b & 0x1F)
        if b == 0xC0:
            return None
        if b == 0xC2:
            return False
        if b == 0xC3:
            return True
        if b == 0xC4:
            return self._read(self._read(1)[0])
        if b == 0xC5:
            return self._read(struct.unpack(">H", self._read(2))[0])
        if b == 0xC6:
            return self._read(struct.unpack(">I", self._read(4))[0])
        if b == 0xCA:
            return struct.unpack(">f", self._read(4))[0]
        if b == 0xCB:
            return struct.unpack(">d", self._read(8))[0]
        if b == 0xCC:
            return self._read(1)[0]
        if b == 0xCD:
            return struct.unpack(">H", self._read(2))[0]
        if b == 0xCE:
            return struct.unpack(">I", self._read(4))[0]
        if b == 0xCF:
            return struct.unpack(">Q", self._read(8))[0]
        if b == 0xD0:
            return struct.unpack(">b", self._read(1))[0]
        if b == 0xD1:
            return struct.unpack(">h", self._read(2))[0]
        if b == 0xD2:
            return struct.unpack(">i", self._read(4))[0]
        if b == 0xD3:
            return struct.unpack(">q", self._read(8))[0]
        if b == 0xD9:
            return self._str(self._read(1)[0])
        if b == 0xDA:
            return self._str(struct.unpack(">H", self._read(2))[0])
        if b == 0xDB:
            return self._str(struct.unpack(">I", self._read(4))[0])
        if b == 0xDC:
            return self._arr(struct.unpack(">H", self._read(2))[0])
        if b == 0xDD:
            return self._arr(struct.unpack(">I", self._read(4))[0])
        if b == 0xDE:
            return self._map(struct.unpack(">H", self._read(2))[0])
        if b == 0xDF:
            return self._map(struct.unpack(">I", self._read(4))[0])
        raise ValueError(f"Unsupported MsgPack tag 0x{b:02x}")

    def _str(self, n: int) -> str:
        return self._read(n).decode("utf-8", errors="replace")

    def _arr(self, n: int) -> list[Any]:
        return [self.unpack() for _ in range(n)]

    def _map(self, n: int) -> dict[str, Any]:
        out: dict[str, Any] = {}
        for _ in range(n):
            k = self.unpack()
            out[k if isinstance(k, str) else str(k)] = self.unpack()
        return out


def unpack_msgpack(data: bytes) -> Any:
    r = MsgPackReader(data)
    objs = []
    while r.pos < r.n:
        objs.append(r.unpack())
    return objs[0] if len(objs) == 1 else objs


def _patch_binunicode_to_bytes(raw: bytes) -> bytes:
    """Convert non-UTF8 BINUNICODE payloads (embedded BoltNN weight blobs) in data.pkl to BINBYTES."""
    buf = bytearray(raw)
    idx, n = 0, len(buf)
    while True:
        idx = raw.find(b"X", idx)
        if idx == -1 or idx + 5 > n:
            break
        ln = struct.unpack_from("<I", raw, idx + 1)[0]
        if 1000 < ln < n - idx - 5:
            try:
                raw[idx + 5 : idx + 5 + ln].decode("utf-8")
            except UnicodeDecodeError:
                buf[idx] = ord("B")
                idx += 5 + ln
                continue
        idx += 1
    return bytes(buf)


class _DummyObj:
    _full_name = "Dummy"

    def __new__(cls, *args: Any) -> "_DummyObj":
        obj = object.__new__(cls)
        obj._cls_name = cls._full_name
        obj._args = args
        obj._state = None
        return obj

    def __init__(self, *args: Any) -> None:
        pass

    def __setstate__(self, state: Any) -> None:
        self._state = state


def _unpickle_ptl_numpy(raw_pkl: bytes, zf: zipfile.ZipFile, storage_prefix: str) -> Any:
    """Safely unpickle TorchScript Mobile archive/*.pkl directly into NumPy arrays (no PyTorch)."""
    np = _require_numpy()

    class _PTLUnpickler(pickle.Unpickler):
        def find_class(self, module: str, name: str) -> Any:
            full = f"{module}.{name}"
            if module == "collections" and name == "OrderedDict":
                return OrderedDict
            if full == "torch._utils._rebuild_tensor_v2":
                def _rebuild(storage: np.ndarray, offset: int, size: tuple[int, ...], stride: Any, _rg: Any, _h: Any):
                    shape = tuple(int(d) for d in size)
                    if offset < 0:
                        raise ValueError(f"Negative tensor storage offset: {offset}")
                    if not shape:
                        if offset >= len(storage):
                            raise ValueError(
                                f"Scalar tensor offset {offset} out of bounds for storage length {len(storage)}"
                            )
                        return storage[offset : offset + 1].copy().reshape(())
                    if any(d < 0 for d in shape):
                        raise ValueError(f"Invalid negative tensor shape: {shape}")
                    if any(d == 0 for d in shape):
                        if offset > len(storage):
                            raise ValueError(
                                f"Empty tensor offset {offset} out of bounds for storage length {len(storage)}"
                            )
                        return np.empty(shape, dtype=storage.dtype)
                    if stride is not None and len(stride) > 0:
                        strides = tuple(int(s) for s in stride)
                        if len(strides) != len(shape):
                            raise ValueError(
                                f"Tensor stride rank {len(strides)} does not match shape rank {len(shape)}"
                            )
                        if any(s < 0 for s in strides):
                            raise ValueError(f"Negative tensor strides are not supported: {strides}")
                        max_index = offset + sum((d - 1) * s for d, s in zip(shape, strides))
                        if max_index >= len(storage):
                            raise ValueError(
                                f"Strided tensor view out of storage bounds: max_index={max_index}, "
                                f"storage_len={len(storage)}"
                            )
                        view = np.lib.stride_tricks.as_strided(
                            storage[offset:],
                            shape=shape,
                            strides=tuple(s * storage.itemsize for s in strides),
                        )
                        return view.copy()
                    numel = int(np.prod(shape))
                    if offset + numel > len(storage):
                        raise ValueError(
                            f"Tensor slice [{offset}:{offset + numel}] out of bounds for storage length {len(storage)}"
                        )
                    return storage[offset : offset + numel].copy().reshape(shape)
                return _rebuild
            if full in ("torch.jit._pickle.build_intlist", "torch.jit._pickle.build_doublelist"):
                return list
            if full == "torch.jit._pickle.restore_type_tag":
                return lambda v, _t: v
            return type(name, (_DummyObj,), {"_full_name": full})

        def persistent_load(self, pid: Any) -> Any:
            _, st_cls, key, _loc, _numel = pid
            cls_name = getattr(st_cls, "__name__", str(st_cls))
            raw = zf.read(f"{storage_prefix}{key}")
            dtype = np.uint8 if "Byte" in cls_name else np.float32
            return np.frombuffer(raw, dtype=dtype)

    return _PTLUnpickler(io.BytesIO(raw_pkl)).load()


# ============================================================================
# 5. QHTA & QBIN Packers (byte-for-byte identical to native runtime schema)
# ============================================================================

def _pad_shape_4d(shape: list[int]) -> tuple[int, int, int, int]:
    n = len(shape)
    if n == 0:
        return (1, 1, 1, 1)
    if n == 1:
        return (1, 1, 1, int(shape[0]))
    if n == 2:
        return (int(shape[0]), 1, 1, int(shape[1]))
    if n == 3:
        return (int(shape[0]), 1, int(shape[1]), int(shape[2]))
    if n == 4:
        return (int(shape[0]), int(shape[1]), int(shape[2]), int(shape[3]))
    raise ValueError(f"Unsupported tensor rank > 4: {shape}")


def _extract_ptl_graphs(ptl_bytes: bytes) -> list[tuple[dict[str, Any], bytes]]:
    with zipfile.ZipFile(io.BytesIO(ptl_bytes)) as zf:
        data = zf.read("archive/data.pkl")
    idx, n = 0, len(data)
    pairs: list[tuple[dict[str, Any], bytes]] = []
    while True:
        idx = data.find(b"X", idx)
        if idx == -1 or idx + 5 > n:
            break
        ln = struct.unpack_from("<I", data, idx + 1)[0]
        if 100 < ln < n - idx and data[idx + 5 : idx + 18] == b'{"version": "':
            g = json.loads(data[idx + 5 : idx + 5 + ln].decode("utf-8"))
            j = idx + 5 + ln
            blob = b""
            while j < min(n - 5, idx + 5 + ln + 200):
                if data[j : j + 1] == b"X":
                    bln = struct.unpack_from("<I", data, j + 1)[0]
                    if 100 < bln < n - j:
                        blob = data[j + 5 : j + 5 + bln]
                        idx = j + 5 + bln
                        break
                j += 1
            else:
                idx += 5 + ln
            pairs.append((g, blob))
        else:
            idx += 1
    return pairs


def _read_f32(cmap: dict[int, dict], blob: bytes, cid: int) -> float:
    off, ln = cmap[cid]["location"]
    assert ln == 4
    return struct.unpack_from("<f", blob, off)[0]


def _read_i32(cmap: dict[int, dict], blob: bytes, cid: int) -> int:
    off, ln = cmap[cid]["location"]
    assert ln == 4
    return struct.unpack_from("<i", blob, off)[0]


def _find_hta_io_qparams(outer_graph: dict[str, Any], sub: dict[str, Any], blob: bytes):
    sub_cmap = {c["id"]: c for c in sub["const_node"]}
    outer_cmap = {c["id"]: c for c in outer_graph.get("const_node", [])}
    outer_nodes = {nd["id"]: nd for nd in outer_graph["node"]}
    hta_outer = next(nd for nd in outer_graph["node"] if "hta_subgraph" in nd)
    hta_outer_id = hta_outer["id"]

    in_node = next(sn for sn in sub["node"] if sn["op"] == "HTA_OP_INPUT")
    out_node = next(sn for sn in sub["node"] if sn["op"] == "HTA_OP_OUTPUT")

    in_descs = []
    for idx, o in enumerate(in_node["output"]):
        qmin, qmax = 0.0, 1.0
        for sn in sub["node"]:
            if sn["op"] in ("HTA_OP_Supernode_8x8p32to8", "HTA_OP_DepthwiseSupernode_8x8p32to8"):
                if sn["input"][0] == [in_node["id"], idx]:
                    qmin = _read_f32(sub_cmap, blob, sn["input"][2][0])
                    qmax = _read_f32(sub_cmap, blob, sn["input"][3][0])
                    break
        zp, scale, has_q, is_nchw = 0, (qmax - qmin) / 255.0, 0, 0
        if idx < len(hta_outer["input"]):
            cur_id = hta_outer["input"][idx][0]
            visited = set()
            while cur_id in outer_nodes and cur_id not in visited:
                visited.add(cur_id)
                ond = outer_nodes[cur_id]
                if ond["op"] == "OP_Caffe2_QuantizedTranspose_8":
                    is_nchw = 1
                if ond["op"] == "OP_Caffe2_Quantize":
                    zp = _read_i32(outer_cmap, blob, ond["input"][1][0])
                    scale = _read_f32(outer_cmap, blob, ond["input"][2][0])
                    has_q = 1
                    break
                cur_id = ond["input"][0][0] if ond["input"] else -1
        in_descs.append(
            {
                "shape": _pad_shape_4d(o["shape"]),
                "elem_size": int(o["elem_size"]),
                "zero_point": int(zp),
                "scale": float(scale),
                "qmin": float(qmin),
                "qmax": float(qmax),
                "outer_is_nchw": int(is_nchw),
                "has_outer_quant": int(has_q),
            }
        )

    sub_nodes = {sn["id"]: sn for sn in sub["node"]}

    def trace_node_minmax(nid: int) -> tuple[float, float]:
        sn = sub_nodes[nid]
        op = sn["op"]
        if op in ("HTA_OP_Supernode_8x8p32to8", "HTA_OP_DepthwiseSupernode_8x8p32to8"):
            return _read_f32(sub_cmap, blob, sn["input"][10][0]), _read_f32(sub_cmap, blob, sn["input"][11][0])
        if op == "HTA_OP_QuantizedAdd_8p8to8":
            return _read_f32(sub_cmap, blob, sn["input"][6][0]), _read_f32(sub_cmap, blob, sn["input"][7][0])
        if op in ("HTA_OP_QuantizedAvgPool_8", "HTA_OP_QuantizedMaxPool_8"):
            return trace_node_minmax(sn["input"][0][0])
        return (0.0, 1.0)

    out_descs = []
    for idx, ref in enumerate(out_node["input"]):
        prod = sub_nodes[ref[0]]
        o = prod["output"][ref[1]]
        qmin, qmax = trace_node_minmax(ref[0])
        zp, scale, has_q, is_nchw = 0, (qmax - qmin) / 255.0, 0, 0
        frontier = [(hta_outer_id, idx * 3)]
        seen = set()
        while frontier:
            src = frontier.pop(0)
            if src in seen:
                continue
            seen.add(src)
            for ond in outer_graph["node"]:
                if [src[0], src[1]] in ond.get("input", []):
                    if ond["op"] == "OP_Caffe2_QuantizedTranspose_8":
                        is_nchw = 1
                        frontier.append((ond["id"], 0))
                    elif ond["op"] == "OP_Caffe2_Dequantize":
                        zp = _read_i32(outer_cmap, blob, ond["input"][1][0])
                        scale = _read_f32(outer_cmap, blob, ond["input"][2][0])
                        has_q = 1
        out_descs.append(
            {
                "shape": _pad_shape_4d(o["shape"]),
                "elem_size": int(o["elem_size"]),
                "zero_point": int(zp),
                "scale": float(scale),
                "qmin": float(qmin),
                "qmax": float(qmax),
                "outer_is_nchw": int(is_nchw),
                "has_outer_quant": int(has_q),
            }
        )
    return in_descs, out_descs


def build_qhta_bytes(name: str, outer_graph: dict[str, Any], blob: bytes, op_table: dict[str, int]) -> bytes:
    sub = next(nd["hta_subgraph"] for nd in outer_graph["node"] if "hta_subgraph" in nd)
    in_descs, out_descs = _find_hta_io_qparams(outer_graph, sub, blob)

    const_records = []
    packed_payload = bytearray()
    for c in sub["const_node"]:
        cid = int(c["id"])
        shape4 = _pad_shape_4d(c["shape"])
        src_off, src_len = int(c["location"][0]), int(c["location"][1])
        dst_off = 0 if src_len == 0 else len(packed_payload)
        if src_len:
            packed_payload.extend(blob[src_off : src_off + src_len])
        const_records.append((cid, shape4, dst_off, src_len))

    op_bytes = bytearray()
    for sn in sub["node"]:
        op_name = sn["op"]
        if op_name not in op_table:
            raise KeyError(f"Unknown HTA op not in libhta_hexagon_runtime.so: {op_name}")
        op_id = op_table[op_name]
        pad_id = PADDING_MAP[sn.get("padding", "HTA_NN_PAD_NA")]
        inps = sn.get("input", [])
        outs = sn.get("output", [])
        op_bytes.extend(struct.pack("<5I", int(sn["id"]), op_id, pad_id, len(inps), len(outs)))
        for src_id, out_idx in inps:
            op_bytes.extend(struct.pack("<2I", int(src_id), int(out_idx)))
        for o in outs:
            s4 = _pad_shape_4d(o["shape"])
            op_bytes.extend(struct.pack("<6I", 4, s4[0], s4[1], s4[2], s4[3], int(o["elem_size"])))

    io_bytes = bytearray()
    for d in in_descs + out_descs:
        io_bytes.extend(
            struct.pack(
                "<5Ii3f2I",
                d["shape"][0], d["shape"][1], d["shape"][2], d["shape"][3],
                d["elem_size"], d["zero_point"], d["scale"], d["qmin"], d["qmax"],
                d["outer_is_nchw"], d["has_outer_quant"],
            )
        )

    const_bytes = bytearray()
    for cid, s4, doff, dlen in const_records:
        const_bytes.extend(struct.pack("<7I", cid, s4[0], s4[1], s4[2], s4[3], doff, dlen))

    header_size = struct.calcsize("<2I64s8I")
    payload_offset = header_size + len(io_bytes) + len(const_bytes) + len(op_bytes)
    header = struct.pack(
        "<2I64s8I",
        QHTA_MAGIC,
        QHTA_VERSION,
        name.encode("ascii")[:63].ljust(64, b"\x00"),
        len(in_descs),
        len(out_descs),
        len(const_records),
        len(sub["node"]),
        payload_offset,
        len(packed_payload),
        0,
        0,
    )
    return header + bytes(io_bytes) + bytes(const_bytes) + bytes(op_bytes) + bytes(packed_payload)


def build_qbin_bytes(quest_files: dict[str, bytes]) -> bytes:
    np = _require_numpy()
    tensors: dict[str, np.ndarray] = {}

    # 1. DETV62 outer conv + LUT params
    det_g = json.loads(quest_files["detection/DETV62.json"].decode("utf-8"))
    det_b = quest_files["detection/DETV62.bin"]
    cmap = {c["id"]: c for c in det_g["const_node"]}

    in_zp = float(_read_i32(cmap, det_b, 18))
    w_zp = float(_read_i32(cmap, det_b, 19))
    out_zp = float(_read_i32(cmap, det_b, 20))
    off21, ln21 = cmap[21]["location"]
    mult = struct.unpack_from("<d", det_b, off21)[0] if ln21 == 8 else struct.unpack_from("<f", det_b, off21)[0]
    off22, ln22 = cmap[22]["location"]
    w_packed = np.frombuffer(det_b[off22 : off22 + ln22], dtype=np.uint8).reshape(cmap[22]["shape"])
    w_unpacked = np.zeros((32, 9), dtype=np.float32)
    for c_out in range(32):
        for s in range(9):
            w_unpacked[c_out, s] = float(w_packed[0, s // 4, c_out, s % 4])
    off23, ln23 = cmap[23]["location"]
    b_i32 = np.frombuffer(det_b[off23 : off23 + ln23], dtype=np.int32).astype(np.float32)
    tensors["det_conv_w"] = (w_unpacked - w_zp).astype(np.float32)
    tensors["det_conv_b"] = b_i32
    tensors["det_conv_params"] = np.array([in_zp, out_zp, float(mult)], dtype=np.float32)

    hc_zp, hc_sc = float(_read_i32(cmap, det_b, 26)), float(_read_f32(cmap, det_b, 27))
    hc_mul = struct.unpack_from("<f", det_b, cmap[30]["location"][0])[0]
    hr_zp, hr_sc = float(_read_i32(cmap, det_b, 33)), float(_read_f32(cmap, det_b, 34))
    hr_mul = struct.unpack_from("<f", det_b, cmap[37]["location"][0])[0]
    tensors["det_post_params"] = np.array([hc_zp, hc_sc, hc_mul, hr_zp, hr_sc, hr_mul], dtype=np.float32)

    off40, ln40 = cmap[40]["location"]
    lut = np.frombuffer(det_b[off40 : off40 + ln40], dtype=np.uint8)
    hd_zp, hd_sc = float(_read_i32(cmap, det_b, 46)), float(_read_f32(cmap, det_b, 47))
    tensors["det_hd_lut"] = ((lut.astype(np.float32) - hd_zp) * hd_sc).astype(np.float32)

    # 2. DPEV30MG CPU weights + attributes msgpack
    with zipfile.ZipFile(io.BytesIO(quest_files["dpe/DPEV30MG.ptl"])) as zf:
        consts = _unpickle_ptl_numpy(zf.read("archive/constants.pkl"), zf, "archive/constants/")
        data_pkl = _patch_binunicode_to_bytes(zf.read("archive/data.pkl"))
        root = _unpickle_ptl_numpy(data_pkl, zf, "archive/data/")
        attrs_raw = zf.read("archive/data/0")

    def add_linear(name: str, ctx: Any) -> None:
        w, b, omin, omax = ctx._state
        tensors[f"{name}.w"] = np.asarray(w, dtype=np.float32)
        tensors[f"{name}.b"] = np.asarray(b, dtype=np.float32) if b is not None else np.zeros(w.shape[0], dtype=np.float32)
        tensors[f"{name}.clamp"] = np.array(
            [float(omin) if omin is not None else -1e30, float(omax) if omax is not None else 1e30],
            dtype=np.float32,
        )

    def add_conv(name: str, ctx: Any) -> None:
        w, b, stride, padding, dilation, groups, omin, omax = ctx._state
        tensors[f"{name}.w"] = np.asarray(w, dtype=np.float32)
        tensors[f"{name}.b"] = np.asarray(b, dtype=np.float32) if b is not None else np.zeros(w.shape[0], dtype=np.float32)
        tensors[f"{name}.meta"] = np.array(
            [
                float(stride[0]), float(stride[1]),
                float(padding[0]), float(padding[1]),
                float(dilation[0]), float(groups),
                float(omin) if omin is not None else -1e30,
                float(omax) if omax is not None else 1e30,
            ],
            dtype=np.float32,
        )

    add_linear("c0_vis_lin", consts[0])
    add_linear("c1_skel_lin", consts[1])
    tensors["c2_bn_w"] = np.asarray(consts[2], dtype=np.float32)
    tensors["c3_bn_b"] = np.asarray(consts[3], dtype=np.float32)
    tensors["c4_bn_mean"] = np.asarray(consts[4], dtype=np.float32)
    tensors["c5_bn_var"] = np.asarray(consts[5], dtype=np.float32)
    for idx, nm in [
        (6, "c6_rnn0"), (7, "c7_rnn1"), (8, "c8_rnn2"),
        (9, "c9_pose_r0c0"), (10, "c10_pose_r0c1"),
        (11, "c11_pose_r1c0"), (12, "c12_pose_r1c1"), (13, "c13_pose_out"),
        (14, "c14_exist0"), (15, "c15_exist1"),
        (16, "c16_mg_proj"),
        (17, "c17_scale_r0c0"), (18, "c18_scale_r0c1"),
        (19, "c19_scale_r1c0"), (20, "c20_scale_r1c1"), (21, "c21_scale_out"),
    ]:
        add_conv(nm, consts[idx])

    tensors["wrist_sample_pts"] = np.asarray(
        root._state["_skel_pose_regressor"]._state["_left_wrist_sample_points"], dtype=np.float32
    )

    # Skeleton assets directly from defaultfbx_restSkeletons.msgpack & defaultfbx_{L,R}.msgpack
    skels = unpack_msgpack(quest_files["common/defaultfbx_restSkeletons.msgpack"])
    bone_parent = np.array([-1, 0, 1, 2, 3, 4, 1, 6, 7, 1, 9, 10, 1, 12, 13, 1, 15, 16, 17], dtype=np.int32)
    bone_t = np.zeros((2, 19, 3), dtype=np.float32)
    bone_q = np.zeros((2, 19, 4), dtype=np.float32)
    joint_axes_utility = np.zeros((2, 22, 3), dtype=np.float32)
    joint_limits_utility = np.zeros((2, 22, 2), dtype=np.float32)
    for h in range(2):
        for i, b in enumerate(skels[h]["bones"]):
            bone_t[h, i] = b["t"]
            bone_q[h, i] = b["r"]
        jts, lims = skels[h]["joints"], skels[h]["jalimits"]
        for u_idx in range(22):
            src_idx = (u_idx + 2) % 22
            joint_axes_utility[h, u_idx] = jts[src_idx]
            joint_limits_utility[h, u_idx] = lims[src_idx]

    def _q2m(q: np.ndarray) -> np.ndarray:
        x, y, z, w = q
        return np.array(
            [
                [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)],
            ],
            dtype=np.float64,
        )

    Rw: list[np.ndarray] = [np.eye(3)] * 19
    tw: list[np.ndarray] = [np.zeros(3)] * 19
    for i in range(19):
        Ri = _q2m(bone_q[0, i])
        ti = bone_t[0, i].astype(np.float64)
        p = int(bone_parent[i])
        if p == -1:
            Rw[i], tw[i] = Ri, ti
        else:
            Rw[i] = Rw[p] @ Ri
            tw[i] = tw[p] + Rw[p] @ ti

    util_to_bone = [2, 3, 4, 5, 6, 6, 7, 8, 9, 9, 10, 11, 12, 12, 13, 14, 16, 16, 17, 18, 1, 1]
    Rx180 = np.diag([1.0, -1.0, -1.0])
    dpe_rest_pos_m = np.zeros((22, 3), dtype=np.float32)
    dpe_rest_axes = np.zeros((22, 3), dtype=np.float32)
    for u_idx in range(22):
        bi = util_to_bone[u_idx]
        dpe_rest_pos_m[u_idx] = (Rx180 @ (tw[bi] * 0.001)).astype(np.float32)
        dpe_rest_axes[u_idx] = (Rx180 @ (Rw[bi] @ joint_axes_utility[0, u_idx].astype(np.float64))).astype(np.float32)

    # Self-verify against _skel_proj_layers BatchNorm stats
    skel_in = np.concatenate([dpe_rest_axes, dpe_rest_pos_m], axis=-1).reshape(132)
    lin_out = tensors["c1_skel_lin.w"] @ skel_in + tensors["c1_skel_lin.b"]
    cmin, cmax = tensors["c1_skel_lin.clamp"]
    lin_out = np.clip(lin_out, cmin, cmax).reshape(4, 16)
    z = (lin_out - tensors["c4_bn_mean"][:, None]) / np.sqrt(tensors["c5_bn_var"][:, None] + 1e-5)
    z_rms = float(np.sqrt(np.mean(z * z)))
    if not (0.8 <= z_rms <= 1.2):
        raise RuntimeError(f"Skeleton projection BN check failed: z_rms={z_rms:.4f}")

    tensors["skel_bone_parent"] = bone_parent.astype(np.float32)
    tensors["skel_bone_t_mm"] = bone_t
    tensors["skel_bone_q_xyzw"] = bone_q
    tensors["skel_joint_axes"] = joint_axes_utility
    tensors["skel_joint_limits"] = joint_limits_utility
    tensors["dpe_rest_pos_m"] = dpe_rest_pos_m
    tensors["dpe_rest_axes"] = dpe_rest_axes

    fbx_l = unpack_msgpack(quest_files["common/defaultfbx_L.msgpack"])
    fbx_r = unpack_msgpack(quest_files["common/defaultfbx_R.msgpack"])
    marker_names = [
        "thumb_finger_tip_marker",
        "index_finger_tip_marker",
        "middle_finger_tip_marker",
        "ring_finger_tip_marker",
        "pinky_finger_tip_marker",
        "palm_center_marker",
    ]
    markers_mm = np.zeros((2, 6, 3), dtype=np.float32)
    for h, fbx in enumerate([fbx_l, fbx_r]):
        nodes_by_name: dict[str, dict[str, Any]] = {}

        def _collect(obj: Any) -> None:
            if isinstance(obj, dict):
                if "name" in obj and any(k in obj for k in ("t", "local_translation", "translation", "TranslationOffset")):
                    nodes_by_name[str(obj["name"])] = obj
                for v in obj.values():
                    _collect(v)
            elif isinstance(obj, list):
                for v in obj:
                    _collect(v)

        _collect(fbx)
        for mi, mn in enumerate(marker_names):
            found = None
            for k, v in nodes_by_name.items():
                if mn in k:
                    for tk in ("t", "local_translation", "translation", "TranslationOffset"):
                        if tk in v:
                            found = np.array(v[tk], dtype=np.float32) * 10.0
                            break
                    if found is not None:
                        break
            if found is None:
                defaults_l = [
                    [24.59, -1.03, 0.67],
                    [22.36, -1.03, 0.30],
                    [24.96, -1.14, 0.31],
                    [24.33, -1.61, 0.26],
                    [21.92, -1.22, -0.25],
                    [81.76, 20.54, -4.24],
                ]
                found = np.array(defaults_l[mi], dtype=np.float32) * (1.0 if h == 0 else -1.0)
            markers_mm[h, mi] = found
    tensors["skel_markers_mm"] = markers_mm

    attrs = unpack_msgpack(attrs_raw)
    ss = attrs["sigma_scales"]
    tensors["sigma_mv"] = np.array(ss["MultiV_Use_PredS"][:21], dtype=np.float32)
    tensors["sigma_sv"] = np.array(ss["SingleV_Use_PredS"][:21], dtype=np.float32)

    # 3. MGV30MG CPU causal dilated 1D TCN + 8x64 linear decoder
    with zipfile.ZipFile(io.BytesIO(quest_files["microgesture/MGV30MG.ptl"])) as zf:
        raw = zf.read("archive/data.pkl")
        dec_w = np.frombuffer(zf.read("archive/data/2"), dtype=np.float32).reshape(8, 64).copy()
        dec_b = np.frombuffer(zf.read("archive/data/3"), dtype=np.float32).reshape(8).copy()

    idx = raw.find(b'{"version": "HEXAGON-0.1"')
    if idx < 0:
        raise RuntimeError("HEXAGON-0.1 graph not found in MGV30MG.ptl")
    g, end_pos = json.JSONDecoder().raw_decode(raw[idx:].decode("latin1"))
    bpos = raw.find(struct.pack("<I", 207639), idx + end_pos)
    if bpos < 0:
        raise RuntimeError("MGV30MG weight blob (207639 B) not found")
    blob = raw[bpos + 4 : bpos + 4 + 207639]
    mg_cmap = {c["id"]: c for c in g["const_node"]}
    mg_nmap = {n["id"]: n for n in g["node"]}

    def r_i32(cid: int) -> list[int]:
        off, sz = mg_cmap[cid]["location"]
        return list(struct.unpack_from(f"<{sz // 4}i", blob, off))

    def r_f32(cid: int) -> list[float]:
        off, sz = mg_cmap[cid]["location"]
        return list(struct.unpack_from(f"<{sz // 4}f", blob, off))

    def r_f64_or_f32(cid: int) -> float:
        off, sz = mg_cmap[cid]["location"]
        return struct.unpack_from("<d", blob, off)[0] if sz == 8 else struct.unpack_from("<f", blob, off)[0]

    def unpack_hvx_conv_w(w_cid: int, log_sh: list[int]) -> np.ndarray:
        _, kW, Cin, Cout = log_sh
        off, sz = mg_cmap[w_cid]["location"]
        wp = np.frombuffer(blob[off : off + sz], dtype=np.uint8).reshape(mg_cmap[w_cid]["shape"])
        w = np.zeros((Cout, kW, Cin), dtype=np.int32)
        for co in range(Cout):
            co_b, co_r = co // 32, co % 32
            for kw in range(kW):
                for ci in range(Cin):
                    s = kw * Cin + ci
                    w[co, kw, ci] = int(wp[co_b, s // 4, co_r, s % 4])
        return w

    def pack_conv(prefix: str, node: dict[str, Any]) -> None:
        ins = node["input"]
        log_sh = mg_cmap[ins[3][0]]["shape"]
        _, kW, Cin, Cout = log_sh
        w_zp = r_i32(ins[7][0])[0]
        w_sub = unpack_hvx_conv_w(ins[1][0], log_sh) - w_zp
        b_i32 = np.array(r_i32(ins[2][0]), dtype=np.int32)
        in_zp = r_i32(ins[6][0])[0]
        out_zp = r_i32(ins[8][0])[0]
        mult_val = r_f64_or_f32(ins[9][0])
        dil = mg_cmap[ins[10][0]]["shape"][1] if len(ins) > 10 else 1
        m_hi = np.float32(mult_val)
        m_lo = np.float32(mult_val - float(m_hi))
        tensors[f"{prefix}_w"] = w_sub.astype(np.float32)
        tensors[f"{prefix}_b"] = b_i32.astype(np.float32)
        tensors[f"{prefix}_q"] = np.array(
            [float(kW), float(Cin), float(Cout), float(dil), float(in_zp), float(out_zp), float(m_hi), float(m_lo)],
            dtype=np.float32,
        )

    q_nodes = [n for n in g["node"] if n["op"] == "OP_Caffe2_Quantize"]
    dq_nodes = [n for n in g["node"] if n["op"] == "OP_Caffe2_Dequantize"]
    tensors["mg_in_quant"] = np.array([float(r_i32(q_nodes[0]["input"][1][0])[0]), float(r_f32(q_nodes[0]["input"][2][0])[0])], dtype=np.float32)
    tensors["mg_out_dequant"] = np.array([float(r_i32(dq_nodes[0]["input"][1][0])[0]), float(r_f32(dq_nodes[0]["input"][2][0])[0])], dtype=np.float32)
    tensors["mg_dec_w"] = dec_w
    tensors["mg_dec_b"] = dec_b

    add_nodes = [n for n in g["node"] if n["op"] == "OP_Caffe2_QuantizedAdd_8p8to8"]
    if len(add_nodes) != 10:
        raise RuntimeError(f"Expected 10 MGV30MG blocks, got {len(add_nodes)}")
    for bi, n in enumerate(add_nodes):
        ins = n["input"]
        c2 = mg_nmap[ins[0][0]]
        c1 = mg_nmap[c2["input"][0][0]]
        b_node = mg_nmap[ins[1][0]]
        has_skip = b_node["op"] == "OP_Caffe2_QuantizedConv2d_8x8to8"
        pack_conv(f"mg_b{bi}_c1", c1)
        pack_conv(f"mg_b{bi}_c2", c2)
        if has_skip:
            pack_conv(f"mg_b{bi}_sk", b_node)
        tensors[f"mg_b{bi}_add_q"] = np.array(
            [
                1.0 if has_skip else 0.0,
                float(r_i32(ins[2][0])[0]), float(r_f32(ins[3][0])[0]),
                float(r_i32(ins[4][0])[0]), float(r_f32(ins[5][0])[0]),
                float(r_i32(ins[6][0])[0]), float(r_f32(ins[7][0])[0]),
            ],
            dtype=np.float32,
        )

    # Serialize QBIN v1
    names = sorted(tensors.keys())
    header_size = 12 + len(names) * (32 + 4 + 16 + 4 + 4)
    offset = (header_size + 15) & ~15
    dir_bytes = bytearray()
    payload = bytearray(offset - header_size)
    for nm in names:
        arr = np.ascontiguousarray(tensors[nm], dtype=np.float32)
        raw_arr = arr.tobytes()
        nb = nm.encode("ascii")
        assert len(nb) < 32, nm
        sh = list(arr.shape) + [1] * (4 - arr.ndim)
        dir_bytes += nb.ljust(32, b"\x00")
        dir_bytes += struct.pack("<I4III", arr.ndim, sh[0], sh[1], sh[2], sh[3], offset, len(raw_arr))
        payload += raw_arr
        pad = ((len(raw_arr) + 15) & ~15) - len(raw_arr)
        if pad:
            payload += b"\x00" * pad
        offset += len(raw_arr) + pad

    return b"QBIN" + struct.pack("<II", 1, len(names)) + bytes(dir_bytes) + bytes(payload)


REQUIRED_BASE_ZIP_ENTRIES = frozenset({
    "META-INF/com/google/android/update-binary",
    "META-INF/com/google/android/updater-script",
    "module.prop",
    "customize.sh",
    "post-fs-data.sh",
    "service.sh",
    "system/lib64/libHandTracking.so",
    "system/lib64/libopenxr_forwardloader.so",
    "system/lib/libopenxr_forwardloader.so",
    "bin/pico_hand_panel",
})

ASSET_PREFIX = "system/etc/pxr/handtracking/quest/"
OUTPUT_ASSET_NAMES = (
    "detv62_hta.qhta",
    "dpe30_image_encoder.qhta",
    "dpe30_fusion.qhta",
    "quest_dpe30_cpu.qbin",
)
ALLOWED_REINJECT_ASSET_ENTRIES = frozenset(f"{ASSET_PREFIX}{name}" for name in OUTPUT_ASSET_NAMES)


def _validate_base_zip_handle(zf: zipfile.ZipFile, base_zip: Path) -> None:
    infos = zf.infolist()
    seen: set[str] = set()
    duplicates: set[str] = set()
    sizes: dict[str, int] = {}
    for info in infos:
        if info.filename in seen:
            duplicates.add(info.filename)
        seen.add(info.filename)
        sizes[info.filename] = info.file_size
        if ((info.external_attr >> 16) & 0o170000) == stat.S_IFLNK:
            raise ValueError(
                f"--base-zip '{base_zip}' contains a symlink entry '{info.filename}', which is not allowed."
            )
    if duplicates:
        raise ValueError(
            f"--base-zip '{base_zip}' contains duplicate ZIP entries: {', '.join(sorted(duplicates))}"
        )

    if "module.prop" not in seen:
        if "payload.bin" in seen:
            raise ValueError(
                f"--base-zip '{base_zip}' looks like a Quest OTA ZIP (contains payload.bin), "
                "not PicoHandEnhance-base-v*.zip. Pass the OTA ZIP to --quest-ota instead."
            )
        raise ValueError(
            f"--base-zip '{base_zip}' is missing module.prop. "
            "Expected PicoHandEnhance-base-v*.zip downloaded from Releases."
        )

    prop_text = zf.read("module.prop").decode("utf-8", errors="replace")
    has_id = any(line.strip() == "id=pico_hand_enhance" for line in prop_text.splitlines())
    if not has_id:
        raise ValueError(
            f"--base-zip '{base_zip}' is not a PicoHandEnhance module ZIP "
            "(module.prop must contain 'id=pico_hand_enhance')."
        )

    missing = sorted(REQUIRED_BASE_ZIP_ENTRIES - seen)
    if missing:
        raise ValueError(
            f"--base-zip '{base_zip}' is missing required module entries: {', '.join(missing)}. "
            "Download PicoHandEnhance-base-v*.zip from Releases."
        )

    empty = sorted(name for name in REQUIRED_BASE_ZIP_ENTRIES if sizes.get(name, 0) <= 0)
    if empty:
        raise ValueError(
            f"--base-zip '{base_zip}' has empty required entries: {', '.join(empty)}."
        )

    extra = seen - REQUIRED_BASE_ZIP_ENTRIES
    unexpected = sorted(extra - ALLOWED_REINJECT_ASSET_ENTRIES)
    if unexpected:
        raise ValueError(
            f"--base-zip '{base_zip}' contains unexpected entries: {', '.join(unexpected)}"
        )
    if extra:
        print(
            f"[WARN] Re-injecting over existing ready ZIP assets: {', '.join(sorted(extra))}",
            file=sys.stderr,
        )


def validate_base_zip(base_zip: Path) -> None:
    if not base_zip.is_file():
        raise FileNotFoundError(f"Base Magisk ZIP not found: {base_zip}")
    try:
        with zipfile.ZipFile(base_zip, "r") as zf:
            _validate_base_zip_handle(zf, base_zip)
    except zipfile.BadZipFile as exc:
        raise ValueError(f"--base-zip '{base_zip}' is not a valid ZIP archive.") from exc


def default_out_zip_path(base_zip: Path) -> Path:
    stem = base_zip.stem.replace("-base-", "-")
    if stem.endswith("-base"):
        stem = stem[: -len("-base")]
    if not stem.endswith("-ready"):
        stem += "-ready"
    return base_zip.with_name(f"{stem}.zip")


def _norm_resolved_path(path: Path) -> str:
    return os.path.normcase(str(path.resolve()))


def validate_output_paths(
    *,
    base_zip: Path | None = None,
    out_zip: Path | None = None,
    out_dir: Path | None = None,
    quest_ota: Path | None = None,
    pico_hta_so: Path | None = None,
) -> None:
    inputs: list[tuple[str, Path]] = []
    if quest_ota is not None:
        inputs.append(("--quest-ota", quest_ota))
    if base_zip is not None:
        inputs.append(("--base-zip", base_zip))
    if pico_hta_so is not None:
        inputs.append(("--pico-hta-so", pico_hta_so))

    outputs: list[tuple[str, Path]] = []
    if base_zip is not None:
        effective_out_zip = out_zip if out_zip is not None else default_out_zip_path(base_zip)
        outputs.append(("--out-zip", effective_out_zip))
    elif out_zip is not None:
        outputs.append(("--out-zip", out_zip))
    if out_dir is not None:
        for asset_name in OUTPUT_ASSET_NAMES:
            outputs.append((f"--out-dir/{asset_name}", out_dir / asset_name))

    resolved_inputs = [(label, p, _norm_resolved_path(p)) for label, p in inputs]
    for out_label, out_path in outputs:
        norm_out = _norm_resolved_path(out_path)
        for in_label, in_path, norm_in in resolved_inputs:
            if norm_out == norm_in:
                raise ValueError(
                    f"Output path '{out_path}' ({out_label}) must not overwrite input path "
                    f"'{in_path}' ({in_label}). Choose a different output path."
                )


def inject_into_base_zip(base_zip: Path, out_zip: Path, assets: dict[str, bytes]) -> None:
    if not base_zip.is_file():
        raise FileNotFoundError(f"Base Magisk ZIP not found: {base_zip}")
    out_zip.parent.mkdir(parents=True, exist_ok=True)
    asset_targets = {f"{ASSET_PREFIX}{k}": v for k, v in assets.items()}

    with tempfile.NamedTemporaryFile(dir=out_zip.parent, prefix=".phe-ready-", suffix=".zip.tmp", delete=False) as tf:
        tmp_zip = Path(tf.name)
    try:
        try:
            zin_ctx = zipfile.ZipFile(base_zip, "r")
        except zipfile.BadZipFile as exc:
            raise ValueError(f"--base-zip '{base_zip}' is not a valid ZIP archive.") from exc
        with zin_ctx as zin:
            _validate_base_zip_handle(zin, base_zip)
            with zipfile.ZipFile(
                tmp_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6
            ) as zout:
                for item in zin.infolist():
                    if item.filename in asset_targets:
                        continue
                    data = zin.read(item)
                    if item.filename in REQUIRED_BASE_ZIP_ENTRIES and len(data) == 0:
                        raise ValueError(
                            f"--base-zip '{base_zip}' has empty required entry '{item.filename}'."
                        )
                    zout.writestr(item, data)
                for arc, data in asset_targets.items():
                    zi = zipfile.ZipInfo(arc)
                    zi.compress_type = zipfile.ZIP_DEFLATED
                    zi.create_system = 3
                    zi.external_attr = ((stat.S_IFREG | 0o644) & 0xFFFF) << 16
                    zout.writestr(zi, data)

        with zipfile.ZipFile(tmp_zip, "r") as zchk:
            bad = zchk.testzip()
            if bad is not None:
                raise RuntimeError(f"Corrupt entry in output ZIP: {bad}")
            for arc, data in asset_targets.items():
                if hashlib.sha256(zchk.read(arc)).hexdigest() != hashlib.sha256(data).hexdigest():
                    raise RuntimeError(f"SHA-256 verification failed for {arc}")
        tmp_zip.replace(out_zip)
    except Exception:
        if tmp_zip.exists():
            tmp_zip.unlink()
        raise


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Extract & pack Quest 2 v2.10.0 runtime assets for PicoHandEnhance (zero PyTorch)."
    )
    src_grp = parser.add_mutually_exclusive_group(required=True)
    src_grp.add_argument("--quest-dir", help="Local Quest 2 extracted directory (odm/ or etc/handtracking/runtime/)")
    src_grp.add_argument("--quest-ota", help="Local Quest 2 Android A/B OTA ZIP file (reads odm ext4 directly)")
    src_grp.add_argument("--quest-url", help="User-supplied direct HTTP(S) URL to Quest 2 OTA ZIP (Range streaming)")

    parser.add_argument("--pico-hta-so", help="Local path to PICO /vendor/lib64/libhta_hexagon_runtime.so (default: adb pull)")
    parser.add_argument("--adb", default=shutil.which("adb") or "adb", help="Path to adb executable")
    parser.add_argument("--serial", help="ADB device serial (optional)")
    parser.add_argument("--base-zip", help="Path to downloaded PicoHandEnhance-base-v*.zip to inject assets into")
    parser.add_argument("--out-zip", help="Output ready-to-flash Magisk ZIP path (used with --base-zip)")
    parser.add_argument("--out-dir", help="Optional directory to also write the 4 .qhta/.qbin asset files")
    parser.add_argument(
        "--allow-sha256-mismatch",
        action="store_true",
        help="Warn instead of failing if Quest input files do not match verified v2.10.0 SHA-256 digests",
    )
    args = parser.parse_args(argv)

    if not args.base_zip and not args.out_dir:
        parser.error("Specify at least one output: --base-zip (with optional --out-zip) or --out-dir.")

    validate_output_paths(
        base_zip=Path(args.base_zip) if args.base_zip else None,
        out_zip=Path(args.out_zip) if args.out_zip else None,
        out_dir=Path(args.out_dir) if args.out_dir else None,
        quest_ota=Path(args.quest_ota) if args.quest_ota else None,
        pico_hta_so=Path(args.pico_hta_so) if args.pico_hta_so else None,
    )

    if args.base_zip:
        validate_base_zip(Path(args.base_zip))

    _require_numpy()

    # 1. Load PICO HTA opcode table
    if args.pico_hta_so:
        hta_so_bytes = Path(args.pico_hta_so).read_bytes()
    else:
        print("==> Pulling /vendor/lib64/libhta_hexagon_runtime.so via adb (temp only)...")
        hta_so_bytes = pull_pico_hta_so_via_adb(args.adb, args.serial)
    op_table = load_op_table_from_elf64(hta_so_bytes)
    print(f"==> Loaded {len(op_table)} HTA opcodes from libhta_hexagon_runtime.so")

    # 2. Extract Quest 2 runtime files from chosen source
    if args.quest_dir:
        print(f"==> Loading Quest 2 runtime files from directory: {args.quest_dir}")
        quest_files = load_quest_files_from_dir(Path(args.quest_dir))
    elif args.quest_ota:
        print(f"==> Reading Quest 2 runtime files lazily from local OTA ZIP: {args.quest_ota}")
        src, fh = open_local_range_source(Path(args.quest_ota))
        try:
            quest_files = load_quest_files_from_ota_source(src)
        finally:
            fh.close()
        print(f"==> Extracted 7 files reading only {src.bytes_fetched / 1e6:.2f} MB from OTA ZIP")
    else:
        print("==> Streaming Quest 2 runtime files via HTTP Range from user-supplied URL...")
        src = open_http_range_source(args.quest_url)
        quest_files = load_quest_files_from_ota_source(src)
        print(f"==> Extracted 7 files downloading only {src.bytes_fetched / 1e6:.2f} MB over HTTP Range")

    # 3. Verify Quest 2 v2.10.0 SHA-256 digests
    mismatch_count = 0
    for rel, exp_sha in EXPECTED_QUEST_FILES.items():
        got_sha = hashlib.sha256(quest_files[rel]).hexdigest()
        if got_sha != exp_sha:
            mismatch_count += 1
            msg = f"SHA-256 mismatch for {rel}: got {got_sha}, expected {exp_sha}"
            if args.allow_sha256_mismatch:
                print(f"[WARN] {msg}", file=sys.stderr)
            else:
                raise RuntimeError(f"{msg}\n(Expected Quest 2 hollywood build 52371960014500150; pass --allow-sha256-mismatch to override.)")
    if mismatch_count == 0:
        print("==> All 7 Quest 2 v2.10.0 input files passed SHA-256 verification")
    else:
        print(f"==> Proceeding with {mismatch_count} SHA-256 mismatch(es) (--allow-sha256-mismatch)")

    # 4. Pack the 3 .qhta graphs + 1 .qbin CPU weights bundle
    det_json = json.loads(quest_files["detection/DETV62.json"].decode("utf-8"))
    det_blob = quest_files["detection/DETV62.bin"]
    dpe_pairs = _extract_ptl_graphs(quest_files["dpe/DPEV30MG.ptl"])
    if len(dpe_pairs) != 2:
        raise RuntimeError(f"Expected 2 HTA subgraphs in DPEV30MG.ptl, got {len(dpe_pairs)}")

    assets = {
        "detv62_hta.qhta": build_qhta_bytes("detv62_hta", det_json, det_blob, op_table),
        "dpe30_image_encoder.qhta": build_qhta_bytes("dpe30_image_encoder", dpe_pairs[0][0], dpe_pairs[0][1], op_table),
        "dpe30_fusion.qhta": build_qhta_bytes("dpe30_fusion", dpe_pairs[1][0], dpe_pairs[1][1], op_table),
        "quest_dpe30_cpu.qbin": build_qbin_bytes(quest_files),
    }

    for name, data in assets.items():
        print(f"  [PACKED] {name:26s} {len(data):>10,d} B  sha256={hashlib.sha256(data).hexdigest()}")

    # 5. Write outputs
    if args.out_dir:
        out_dir = Path(args.out_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
        for name, data in assets.items():
            (out_dir / name).write_bytes(data)
        print(f"==> Wrote 4 asset files to {out_dir}")

    if args.base_zip:
        base_zip = Path(args.base_zip)
        out_zip = Path(args.out_zip) if args.out_zip else default_out_zip_path(base_zip)
        inject_into_base_zip(base_zip, out_zip, assets)
        print(f"==> Created ready-to-flash Magisk ZIP: {out_zip} ({out_zip.stat().st_size:,} B)")
        push_arg = f'"{out_zip}"' if " " in str(out_zip) else str(out_zip)
        print(
            "\nNext steps:\n"
            f"  1. adb push {push_arg} /sdcard/Download/\n"
            f"  2. Flash /sdcard/Download/{out_zip.name} in Magisk (Modules -> Install from storage)\n"
            "  3. Install the companion APK (adb install -r PicoHandEnhance-v*.apk)\n"
            "  4. Reboot the headset once"
        )

    return 0


if __name__ == "__main__":
    sys.exit(main())
