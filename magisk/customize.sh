# PicoHandEnhance Magisk installer hook (runs inside Magisk/KernelSU/APatch installer shell).

# 1. Hard ABI, Android API, and required system library checks.
SDK="$(getprop ro.build.version.sdk)"
ABI="$(getprop ro.product.cpu.abi)"
if [ "$SDK" != "29" ] || [ "$ABI" != "arm64-v8a" ]; then
  ui_print "!"
  ui_print "! Unsupported platform: SDK=$SDK ABI=$ABI"
  ui_print "! PicoHandEnhance requires PICO OS 5.13.7 (Android 10 / SDK 29, arm64-v8a)."
  ui_print "!"
  abort "Incompatible Android SDK or CPU ABI"
fi

for req_lib in \
  /system/lib64/libHandTracking.so \
  /system/lib64/libtianti_shm_dynamic.so \
  /vendor/lib64/libhta_hexagon_runtime.so \
  /system/lib64/libopenxr_forwardloader.so \
  /system/lib/libopenxr_forwardloader.so
do
  if [ ! -f "$req_lib" ]; then
    ui_print "!"
    ui_print "! Missing required system library: $req_lib"
    ui_print "! This headset or firmware does not match PICO 4 / PICO 4 Pro / PICO Neo 3 on PICO OS 5.13.7."
    ui_print "!"
    abort "Missing required PICO system library"
  fi
done

# 2. Verify headset model and PICO OS version (overrideable for developers via /data/local/tmp/phe_allow_untested).
MODEL="$(getprop ro.product.model)"
DEVICE="$(getprop ro.product.device)"
OS_VER="$(getprop ro.build.display.id)"
IS_SUPPORTED_MODEL=0
case "$MODEL" in
  A8110|A7H10) IS_SUPPORTED_MODEL=1 ;;
esac
if [ "$IS_SUPPORTED_MODEL" -ne 1 ] || [ "$OS_VER" != "5.13.7" ]; then
  if [ -f /data/local/tmp/phe_allow_untested ]; then
    ui_print "! Warning: untested device/firmware (model=$MODEL device=$DEVICE os=$OS_VER)"
    ui_print "! Continuing because /data/local/tmp/phe_allow_untested is present."
  else
    ui_print "!"
    ui_print "! Untested device or firmware detected:"
    ui_print "!   model=$MODEL  device=$DEVICE  PICO OS=$OS_VER"
    ui_print "! Supported targets: PICO 4 / PICO 4 Pro (A8110) and PICO Neo 3 (A7H10), PICO OS 5.13.7."
    ui_print "! To bypass for testing at your own risk, run:"
    ui_print "!   adb shell touch /data/local/tmp/phe_allow_untested"
    ui_print "!"
    abort "Untested device or firmware version"
  fi
fi

# 3. Verify that user-prepared Quest 2 v2.10.0 runtime assets have been injected
#    into the module archive before flashing (base release archives intentionally
#    exclude proprietary Meta/PICO binaries).
ASSET_DIR="$MODPATH/system/etc/pxr/handtracking/quest"
MISSING_ASSETS=""
for f in detv62_hta.qhta dpe30_image_encoder.qhta dpe30_fusion.qhta quest_dpe30_cpu.qbin; do
  if [ ! -s "$ASSET_DIR/$f" ]; then
    MISSING_ASSETS="$MISSING_ASSETS $f"
  fi
done
if [ -n "$MISSING_ASSETS" ]; then
  ui_print "!"
  ui_print "! Missing prepared runtime assets:$MISSING_ASSETS"
  ui_print "! Do not flash PicoHandEnhance-base-*.zip directly."
  ui_print "! Run prepare_assets.py on your PC to extract and inject Quest 2 v2.10.0"
  ui_print "! assets into the base ZIP, then flash the generated *-ready.zip."
  ui_print "!"
  abort "Incomplete PicoHandEnhance base module"
fi

# 4. Preserve genuine stock PICO libHandTracking.so from the device itself as
#    libHandTracking_orig.so so hot-switching to Stock works without redistributing
#    any PICO binary.
STOCK_HT_SHA256="567d21fab839d518d328bf61e875bba295e4a265fbad04747f79c3bfca267ea1"
ORIG_DST="$MODPATH/system/lib64/libHandTracking_orig.so"
# Avoid busybox `awk` (segfaults in Magisk standalone busybox on PICO OS 5.13.7);
# extract the leading digest field with pure POSIX parameter expansion.
sha256_of() {
  _sha_line="$(sha256sum "$1" 2>/dev/null)" || return 1
  printf '%s\n' "${_sha_line%%[[:space:]]*}"
}
is_stock_ht_lib() {
  [ -s "$1" ] || return 1
  # Verify 4-byte ELF magic (\x7fELF)
  if [ "$(od -An -tx1 -N4 "$1" 2>/dev/null | tr -d ' \n\r')" != "7f454c46" ]; then
    return 1
  fi
  GOT_SHA="$(sha256_of "$1")"
  if [ "$MODEL" = "A8110" ] && [ "$OS_VER" = "5.13.7" ]; then
    [ "$GOT_SHA" = "$STOCK_HT_SHA256" ] || return 1
    return 0
  fi
  # Non-A8110 supported models (e.g. PICO Neo 3 A7H10) and untested device/firmware overrides:
  # require valid sha256, >= 1 MiB size, and fail-closed absence of our wrapper marker.
  [ -n "$GOT_SHA" ] || return 1
  FILE_SZ="$(wc -c < "$1" 2>/dev/null | tr -d ' \n\r')"
  [ -n "$FILE_SZ" ] && [ "$FILE_SZ" -ge 1048576 ] 2>/dev/null || return 1
  SCAN_RC="$( { { tr '\0' '\n' < "$1" 2>/dev/null; printf '%s:' "$?" >&3; } | { grep -Fq "persist.pxr.quest_hand.enable" 2>/dev/null; printf '%s' "$?" >&3; }; } 3>&1 )"
  [ "$SCAN_RC" = "0:1" ] || return 1
  return 0
}

if ! is_stock_ht_lib "$ORIG_DST"; then
  rm -f "$ORIG_DST" "$ORIG_DST.tmp"
  MAGISK_MIRROR=""
  if command -v magisk >/dev/null 2>&1; then
    MP="$(magisk --path 2>/dev/null)"
    [ -n "$MP" ] && MAGISK_MIRROR="$MP/.magisk/mirror/system/lib64/libHandTracking.so"
  fi
  for cand in \
    "$MAGISK_MIRROR" \
    /sbin/.magisk/mirror/system/lib64/libHandTracking.so \
    /debug_ramdisk/.magisk/mirror/system/lib64/libHandTracking.so \
    /data/adb/modules/pico_hand_enhance/system/lib64/libHandTracking_orig.so \
    /data/adb/modules_update/pico_hand_enhance/system/lib64/libHandTracking_orig.so \
    /data/adb/modules/quest_handtracking_pico4pro/system/lib64/libHandTracking_orig.so \
    /system/lib64/libHandTracking.so
  do
    [ -n "$cand" ] || continue
    if is_stock_ht_lib "$cand"; then
      SRC_SHA="$(sha256_of "$cand")"
      rm -f "$ORIG_DST.tmp"
      if [ -n "$SRC_SHA" ] && cp -f "$cand" "$ORIG_DST.tmp" && is_stock_ht_lib "$ORIG_DST.tmp"; then
        TMP_SHA="$(sha256_of "$ORIG_DST.tmp")"
        if [ "$TMP_SHA" = "$SRC_SHA" ] && mv -f "$ORIG_DST.tmp" "$ORIG_DST"; then
          ui_print "- Backed up stock libHandTracking.so from $cand"
          break
        fi
      fi
      rm -f "$ORIG_DST.tmp"
    fi
  done
fi

if [ -f "$ORIG_DST" ]; then
  set_perm "$ORIG_DST" 0 0 0644
else
  ui_print "! Warning: could not locate stock libHandTracking.so for hot-switch fallback."
  ui_print "! Quest backend will still operate normally."
  ui_print "! To restore Stock switching: disable PicoHandEnhance, reboot once, then flash again."
fi

# 5. Disable legacy pre-rename module ID if present to avoid mount conflicts.
LEGACY_MOD="/data/adb/modules/quest_handtracking_pico4pro"
if [ -d "$LEGACY_MOD" ] && [ ! -f "$LEGACY_MOD/disable" ]; then
  touch "$LEGACY_MOD/disable"
  ui_print "- Disabled legacy module quest_handtracking_pico4pro"
fi

# 6. Preserve executable permission on module-local helper BEFORE post-fs-data.sh runs
#    on first boot (Magisk's default permission pass normalizes non-system/bin files to 0644).
set_perm "$MODPATH/bin/pico_hand_panel" 0 0 0755
