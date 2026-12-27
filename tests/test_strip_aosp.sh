#!/usr/bin/env bash
# End-to-end test for scripts/strip-aosp.sh on a real synthetic squashfs image.
set -euo pipefail

# With a directory argument, test that extracted release tarball instead of the repo.
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RELEASE_DIR="${1:-}"
[[ -z "${RELEASE_DIR}" ]] || REPO_ROOT="$(cd "${RELEASE_DIR}" && pwd)"
STRIP_SCRIPT="${REPO_ROOT}/scripts/strip-aosp.sh"
BUILD_SCRIPT="${REPO_ROOT}/bridge/build.sh"

TMPDIR_ROOT="$(mktemp -d -t blood-droid-test-strip.XXXXXX)"
cleanup() {
  rm -rf "${TMPDIR_ROOT}"
}
trap cleanup EXIT

IN_ROOT="${TMPDIR_ROOT}/in_rootfs"
OUT_ROOT="${TMPDIR_ROOT}/out_rootfs"
IN_IMG="${TMPDIR_ROOT}/system.in.img"
OUT_IMG="${TMPDIR_ROOT}/system.out.img"

if [[ -z "${RELEASE_DIR}" ]]; then
  echo "[test_strip_aosp] Building blood-droid-bridge..."
  chmod +x "${BUILD_SCRIPT}"
  "${BUILD_SCRIPT}"
fi

BRIDGE_BIN="${REPO_ROOT}/bridge/build/blood-droid-bridge-android-arm64"
if [[ ! -f "${BRIDGE_BIN}" ]]; then
  BRIDGE_BIN="${REPO_ROOT}/bridge/build/blood-droid-bridge-linux-x86_64"
fi
[[ -f "${BRIDGE_BIN}" ]] || { echo "ERROR: bridge binary not found after build" >&2; exit 1; }

echo "[test_strip_aosp] Creating synthetic Android rootfs..."
mkdir -p \
  "${IN_ROOT}/system/priv-app/SystemUI" \
  "${IN_ROOT}/system/priv-app/Trebuchet" \
  "${IN_ROOT}/system/priv-app/SetupWizard" \
  "${IN_ROOT}/system/product/app/DeskClock" \
  "${IN_ROOT}/system/product/priv-app/Eleven" \
  "${IN_ROOT}/system/system_ext/priv-app/LineageParts" \
  "${IN_ROOT}/system/product/app/PhotoTable" \
  "${IN_ROOT}/system/priv-app/LiveWallpapersPicker" \
  "${IN_ROOT}/system/bin" \
  "${IN_ROOT}/system/etc/init"

head -c 524288 /dev/urandom > "${IN_ROOT}/system/priv-app/SystemUI/SystemUI.apk"
head -c 524288 /dev/urandom > "${IN_ROOT}/system/priv-app/Trebuchet/Trebuchet.apk"
head -c 262144 /dev/urandom > "${IN_ROOT}/system/priv-app/SetupWizard/SetupWizard.apk"
head -c 131072 /dev/urandom > "${IN_ROOT}/system/product/app/DeskClock/DeskClock.apk"

for dir in product/priv-app/Eleven system_ext/priv-app/LineageParts \
  product/app/PhotoTable priv-app/LiveWallpapersPicker; do
  head -c 4096 /dev/urandom > "${IN_ROOT}/system/${dir}/${dir##*/}.apk"
done

printf '#!/system/bin/sh\necho app_process64\n' > "${IN_ROOT}/system/bin/app_process64"
chmod 0755 "${IN_ROOT}/system/bin/app_process64"

cat > "${IN_ROOT}/system/build.prop" <<'EOF'
ro.build.product=lineage_waydroid
ro.build.version.release=13
ro.product.cpu.abi=x86_64
EOF

echo "[test_strip_aosp] Packing input squashfs..."
mksquashfs "${IN_ROOT}" "${IN_IMG}" -comp zstd -noappend -quiet

echo "[test_strip_aosp] Running strip-aosp.sh..."
"${STRIP_SCRIPT}" \
  --system "${IN_IMG}" \
  --bridge-bin "${BRIDGE_BIN}" \
  --output "${OUT_IMG}" \
  --format squashfs

echo "[test_strip_aosp] Unpacking output squashfs..."
unsquashfs -f -d "${OUT_ROOT}" "${OUT_IMG}" >/dev/null

fail() {
  echo "[test_strip_aosp] FAIL: $*" >&2
  exit 1
}

cmp "${IN_ROOT}/system/priv-app/SystemUI/SystemUI.apk" "${OUT_ROOT}/system/priv-app/SystemUI/SystemUI.apk" \
  || fail "SystemUI was not preserved"
[[ ! -e "${OUT_ROOT}/system/priv-app/Trebuchet" ]] || fail "Trebuchet was not stripped"
[[ ! -e "${OUT_ROOT}/system/priv-app/SetupWizard" ]] || fail "SetupWizard was not stripped"
[[ ! -e "${OUT_ROOT}/system/product/app/DeskClock" ]] || fail "DeskClock was not stripped"

for dir in product/priv-app/Eleven system_ext/priv-app/LineageParts \
  product/app/PhotoTable priv-app/LiveWallpapersPicker; do
  [[ ! -e "${OUT_ROOT}/system/${dir}" ]] || fail "${dir} was not stripped"
done
[[ -f "${OUT_ROOT}/system/bin/app_process64" ]] || fail "app_process64 was not preserved"
[[ -f "${OUT_ROOT}/system/bin/blood-droid-bridge" ]] || fail "blood-droid-bridge was not injected"
[[ -x "${OUT_ROOT}/system/bin/blood-droid-bridge" ]] || fail "blood-droid-bridge is not executable"
[[ -f "${OUT_ROOT}/system/etc/init/blood-droid-bridge.rc" ]] || fail "blood-droid-bridge.rc was not injected"

grep -q '^ro.hardware.hwcomposer=waydroid$' "${OUT_ROOT}/system/build.prop" \
  || fail "missing ro.hardware.hwcomposer=waydroid in build.prop"
for prop in ro.hardware.gralloc=default persist.waydroid.multi_windows=false \
  waydroid.wayland_display=wayland-0 waydroid.xdg_runtime_dir=/run/blood-droid; do
  grep -qx "${prop}" "${OUT_ROOT}/system/build.prop" || fail "missing ${prop} in build.prop"
done

# Auto-detect: no --bridge-bin / --bridge-rc.
AUTO_BIN="${REPO_ROOT}/bridge/build/blood-droid-bridge-android-x86_64"
if [[ -f "${AUTO_BIN}" ]]; then
  "${STRIP_SCRIPT}" --system "${IN_IMG}" --output "${TMPDIR_ROOT}/auto.img" --format squashfs
  unsquashfs -f -d "${TMPDIR_ROOT}/auto_rootfs" "${TMPDIR_ROOT}/auto.img" >/dev/null
  cmp "${AUTO_BIN}" "${TMPDIR_ROOT}/auto_rootfs/system/bin/blood-droid-bridge" \
    || fail "x86_64 bridge binary was not auto-detected"
  cmp "${REPO_ROOT}/bridge/blood-droid-bridge.rc" "${TMPDIR_ROOT}/auto_rootfs/system/etc/init/blood-droid-bridge.rc" \
    || fail "blood-droid-bridge.rc was not auto-detected"
elif [[ -n "${RELEASE_DIR}" ]]; then
  fail "release is missing ${AUTO_BIN}"
else
  echo "[test_strip_aosp] SKIP auto-detect: no Android x86_64 bridge built"
fi

IN_BYTES="$(stat -c '%s' "${IN_IMG}")"
OUT_BYTES="$(stat -c '%s' "${OUT_IMG}")"
echo "[test_strip_aosp] Input size: ${IN_BYTES} bytes, Output size: ${OUT_BYTES} bytes"
[[ "${OUT_BYTES}" -lt "${IN_BYTES}" ]] || fail "output image (${OUT_BYTES}) is not smaller than input (${IN_BYTES})"

echo "[test_strip_aosp] PASS"
