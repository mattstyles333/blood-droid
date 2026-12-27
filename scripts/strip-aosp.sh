#!/usr/bin/env bash
# strip-aosp.sh — Strip a LineageOS/Waydroid system.img (+ optional vendor.img)
# into a lean headless Android container image for blood-droid.
#
# Never modifies the input images. Mounts or extracts into a temporary workdir,
# strips bloat APKs (Launcher/Trebuchet, SetupWizard, Dialer, LatinIME,
# Wallpapers, etc.), injects blood-droid-bridge.rc and Wayland/hwcomposer
# property overrides, and repacks into squashfs (default) or ext4.
#
# Usage:
#   strip-aosp.sh --system <path> --output <path> [options]
#
# Options:
#   --system PATH        Input LineageOS/Waydroid system.img (required)
#   --vendor PATH        Optional input vendor.img
#   --output PATH        Output image path (required)
#   --format FMT         Output format: squashfs | ext4 (default: squashfs)
#   --bridge-rc PATH     Path to blood-droid-bridge.rc (default: ../bridge/blood-droid-bridge.rc)
#   --bridge-bin PATH    Optional path to blood-droid-bridge binary to inject into /system/bin
#   --lcd-density NUM    ro.sf.lcd_density override (default: 420)
#   --workdir PATH       Temporary working directory (default: mktemp -d)
#   --keep-workdir       Do not remove workdir on exit
#   --dry-run            Validate inputs and print planned actions without modifying files
#   -h, --help           Show this help and exit 0

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

SYSTEM_IMG=""
VENDOR_IMG=""
OUTPUT_IMG=""
FORMAT="squashfs"
BRIDGE_RC="${REPO_ROOT}/bridge/blood-droid-bridge.rc"
BRIDGE_BIN=""
LCD_DENSITY="420"
WORKDIR=""
KEEP_WORKDIR=0
DRY_RUN=0

# Paths relative to the Android system root to remove.
# SystemUI stays: without it Android 13 stalls ~25 s after enableScreen.
STRIP_PATHS=(
  "system/system_ext/priv-app/TrebuchetQuickStep"
  "system/priv-app/TrebuchetQuickStep"
  "system/priv-app/Trebuchet"
  "system/priv-app/Launcher3QuickStep"
  "system/priv-app/Launcher3"
  "system/system_ext/priv-app/LineageSetupWizard"
  "system/priv-app/SetupWizard"
  "system/priv-app/ManagedProvisioning"
  "system/priv-app/Dialer"
  "system/product/priv-app/Dialer"
  "system/product/app/LatinIME"
  "system/app/LatinIME"
  "system/app/LiveWallpapersPicker"
  "system/product/app/WallpaperPicker"
  "system/product/app/LineageBlackTheme"
  "system/product/app/Eleven"
  "system/product/app/Etar"
  "system/product/app/Jelly"
  "system/product/app/Recorder"
  "system/product/app/Gallery2"
  "system/product/app/Aperture"
  "system/product/app/DeskClock"
  "system/product/app/Calculator"
  "system/product/app/ExactCalculator"
  "system/product/app/Email"
  "system/product/app/Messaging"
  "system/product/priv-app/LineageParts"
  "system/product/priv-app/AudioFX"
  "system/app/PrintSpooler"
  "system/app/BasicDreams"
  "system/app/PhotoTable"
  "system/app/EasterEgg"
  "system/app/WallpaperBackup"
  "system/media/bootanimation.zip"
  "system/product/priv-app/Eleven"
  "system/system_ext/priv-app/LineageParts"
  "system/product/app/PhotoTable"
  "system/priv-app/LiveWallpapersPicker"
  # Also handle non-SAR layouts (root = /system)
  "system_ext/priv-app/TrebuchetQuickStep"
  "priv-app/TrebuchetQuickStep"
  "priv-app/Trebuchet"
  "priv-app/Launcher3QuickStep"
  "priv-app/Launcher3"
  "system_ext/priv-app/LineageSetupWizard"
  "priv-app/SetupWizard"
  "priv-app/Dialer"
  "product/app/LatinIME"
  "app/LatinIME"
  "app/LiveWallpapersPicker"
  "product/app/WallpaperPicker"
  "product/priv-app/Eleven"
  "system_ext/priv-app/LineageParts"
  "product/app/PhotoTable"
  "priv-app/LiveWallpapersPicker"
)

usage() {
  sed -n '2,25p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

log() {
  printf '[strip-aosp] %s\n' "$*"
}

die() {
  printf '[strip-aosp] ERROR: %s\n' "$*" >&2
  exit 1
}

human_size() {
  local bytes="$1"
  if command -v numfmt >/dev/null 2>&1; then
    numfmt --to=iec-i --suffix=B "${bytes}"
  else
    printf '%s bytes' "${bytes}"
  fi
}

file_size_bytes() {
  local path="$1"
  stat -c '%s' "${path}" 2>/dev/null || wc -c < "${path}"
}

need_cmd() {
  command -v "$1" >/dev/null 2>&1 || die "required command not found: $1"
}

MOUNT_POINTS=()
CREATED_WORKDIR=""

cleanup() {
  local mp
  for mp in "${MOUNT_POINTS[@]}"; do
    if mountpoint -q "${mp}" 2>/dev/null; then
      log "Unmounting ${mp}"
      umount "${mp}" || true
    fi
  done
  if [[ -n "${CREATED_WORKDIR}" && "${KEEP_WORKDIR}" -eq 0 && -d "${CREATED_WORKDIR}" ]]; then
    rm -rf "${CREATED_WORKDIR}"
  fi
}
trap cleanup EXIT

while [[ $# -gt 0 ]]; do
  case "$1" in
    --system)
      [[ $# -ge 2 ]] || die "--system requires a path"
      SYSTEM_IMG="$2"; shift 2 ;;
    --vendor)
      [[ $# -ge 2 ]] || die "--vendor requires a path"
      VENDOR_IMG="$2"; shift 2 ;;
    --output)
      [[ $# -ge 2 ]] || die "--output requires a path"
      OUTPUT_IMG="$2"; shift 2 ;;
    --format)
      [[ $# -ge 2 ]] || die "--format requires squashfs or ext4"
      FORMAT="$2"; shift 2 ;;
    --bridge-rc)
      [[ $# -ge 2 ]] || die "--bridge-rc requires a path"
      BRIDGE_RC="$2"; shift 2 ;;
    --bridge-bin)
      [[ $# -ge 2 ]] || die "--bridge-bin requires a path"
      BRIDGE_BIN="$2"; shift 2 ;;
    --lcd-density)
      [[ $# -ge 2 ]] || die "--lcd-density requires a number"
      LCD_DENSITY="$2"; shift 2 ;;
    --workdir)
      [[ $# -ge 2 ]] || die "--workdir requires a path"
      WORKDIR="$2"; shift 2 ;;
    --keep-workdir)
      KEEP_WORKDIR=1; shift ;;
    --dry-run)
      DRY_RUN=1; shift ;;
    -h|--help)
      usage
      exit 0 ;;
    *)
      die "unknown option: $1 (try --help)" ;;
  esac
done

[[ -n "${SYSTEM_IMG}" ]] || die "--system is required (try --help)"
[[ -n "${OUTPUT_IMG}" ]] || die "--output is required (try --help)"
[[ "${FORMAT}" == "squashfs" || "${FORMAT}" == "ext4" ]] || die "--format must be squashfs or ext4, got: ${FORMAT}"
[[ "${LCD_DENSITY}" =~ ^[0-9]+$ ]] || die "--lcd-density must be an integer, got: ${LCD_DENSITY}"

AUTO_BRIDGE_BIN=0
if [[ -z "${BRIDGE_BIN}" ]]; then
  AUTO_BRIDGE_BIN=1
fi

require_input() { # label path
  [[ -f "$2" ]] || die "$1 not found: $2"
  [[ -r "$2" ]] || die "$1 not readable: $2"
}
require_input "system image" "${SYSTEM_IMG}"
require_input "blood-droid-bridge.rc" "${BRIDGE_RC}"
[[ -z "${VENDOR_IMG}" ]] || require_input "vendor image" "${VENDOR_IMG}"
[[ -z "${BRIDGE_BIN}" ]] || require_input "bridge binary" "${BRIDGE_BIN}"

# The output is deleted before packing, so it must not be one of the inputs.
OUTPUT_REAL="$(realpath -m -- "${OUTPUT_IMG}")"
for input in "${SYSTEM_IMG}" "${VENDOR_IMG}" "${BRIDGE_RC}" "${BRIDGE_BIN}"; do
  [[ -n "${input}" ]] || continue
  if [[ "${OUTPUT_REAL}" == "$(realpath -m -- "${input}")" || "${OUTPUT_IMG}" -ef "${input}" ]]; then
    die "--output would overwrite an input: ${input}"
  fi
  if [[ -n "${WORKDIR}" ]]; then
    case "$(realpath -m -- "${input}")" in
      "$(realpath -m -- "${WORKDIR}")"/rootfs/* | "$(realpath -m -- "${WORKDIR}")"/raw.img)
        die "input would be deleted as stale --workdir content: ${input}" ;;
    esac
  fi
done

if [[ "${DRY_RUN}" -eq 1 ]]; then
  log "DRY RUN — no files will be modified"
  log "Input system.img : ${SYSTEM_IMG}"
  [[ -n "${VENDOR_IMG}" ]] && log "Input vendor.img : ${VENDOR_IMG}"
  log "Output image     : ${OUTPUT_IMG} (${FORMAT})"
  log "Bridge init.rc   : ${BRIDGE_RC}"
  [[ -n "${BRIDGE_BIN}" ]] && log "Bridge binary    : ${BRIDGE_BIN}"
  log "LCD density      : ${LCD_DENSITY}"
  log "Would strip ${#STRIP_PATHS[@]} bloat path patterns (Trebuchet, SetupWizard, Dialer, LatinIME, Wallpapers, etc.)"
  log "Would inject properties:"
  log "  ro.hardware.gralloc=default"
  log "  ro.hardware.hwcomposer=waydroid"
  log "  persist.waydroid.multi_windows=false"
  log "  waydroid.wayland_display=wayland-0"
  log "  waydroid.xdg_runtime_dir=/run/blood-droid"
  log "  ro.sf.lcd_density=${LCD_DENSITY}"
  exit 0
fi

if [[ -z "${WORKDIR}" ]]; then
  WORKDIR="$(mktemp -d -t blood-droid-strip.XXXXXX)"
  CREATED_WORKDIR="${WORKDIR}"
else
  mkdir -p "${WORKDIR}"
fi

RAW_IMG="${WORKDIR}/raw.img"
ROOT_DIR="${WORKDIR}/rootfs"
if [[ -e "${ROOT_DIR}" || -L "${ROOT_DIR}" ]]; then
  log "Removing stale ${ROOT_DIR}"
  [[ -L "${ROOT_DIR}" ]] || chmod -R u+rwX "${ROOT_DIR}"
  rm -rf "${ROOT_DIR}"
fi
mkdir -p "${ROOT_DIR}"

BEFORE_BYTES="$(file_size_bytes "${SYSTEM_IMG}")"
if [[ -n "${VENDOR_IMG}" ]]; then
  BEFORE_BYTES=$((BEFORE_BYTES + $(file_size_bytes "${VENDOR_IMG}")))
fi
log "Input size: $(human_size "${BEFORE_BYTES}")"

detect_and_extract() {
  local img="$1"
  local dest="$2"
  local magic
  magic="$(file -b "${img}" 2>/dev/null || true)"
  local sig4
  sig4="$(head -c 4 "${img}" 2>/dev/null || true)"

  if [[ "${magic}" == *"Squashfs"* || "${sig4}" == "hsqs" || "${sig4}" == "sqsh" ]]; then
    need_cmd unsquashfs
    log "Extracting squashfs ${img} -> ${dest}"
    unsquashfs -f -d "${dest}" "${img}"
    return 0
  fi

  local raw_img="${img}"
  if [[ "${magic}" == *"Android sparse image"* ]]; then
    need_cmd simg2img
    log "Converting Android sparse image ${img} -> ${RAW_IMG}"
    simg2img "${img}" "${RAW_IMG}"
    raw_img="${RAW_IMG}"
  fi

  if [[ "$(id -u)" -eq 0 ]]; then
    local mnt="${WORKDIR}/mnt"
    mkdir -p "${mnt}"
    log "Loop-mounting ${raw_img} (ro) -> ${mnt}"
    mount -o ro,loop "${raw_img}" "${mnt}"
    MOUNT_POINTS+=("${mnt}")
    cp -a "${mnt}/." "${dest}/"
    umount "${mnt}"
  else
    need_cmd debugfs
    log "Extracting ext4 ${raw_img} via debugfs -> ${dest}"
    # debugfs exits 0 even when it fails, so judge by stderr. As non-root it cannot
    # restore ownership, which is expected.
    local err="${WORKDIR}/debugfs.err" bad
    debugfs -R "rdump / ${dest}" "${raw_img}" 2>"${err}" || die "debugfs failed: $(tail -n 5 "${err}")"
    bad="$(grep -Ev '^debugfs [0-9]|while changing ownership of ' "${err}" | head -n 10 || true)"
    [[ -z "${bad}" ]] || die "debugfs reported errors extracting ${img}: ${bad}"
  fi
}

detect_and_extract "${SYSTEM_IMG}" "${ROOT_DIR}"

if [[ -n "${VENDOR_IMG}" ]]; then
  mkdir -p "${ROOT_DIR}/vendor"
  detect_and_extract "${VENDOR_IMG}" "${ROOT_DIR}/vendor"
fi

STRIPPED_COUNT=0
for rel in "${STRIP_PATHS[@]}"; do
  target="${ROOT_DIR}/${rel}"
  if [[ -e "${target}" ]]; then
    log "Stripping: ${rel}"
    rm -rf "${target}"
    STRIPPED_COUNT=$((STRIPPED_COUNT + 1))
  fi
done
log "Stripped ${STRIPPED_COUNT} path(s)"

if [[ -d "${ROOT_DIR}/system/etc/init" ]]; then
  INIT_DIR="${ROOT_DIR}/system/etc/init"
  PROP_FILE="${ROOT_DIR}/system/build.prop"
  BIN_DIR="${ROOT_DIR}/system/bin"
else
  INIT_DIR="${ROOT_DIR}/etc/init"
  PROP_FILE="${ROOT_DIR}/build.prop"
  BIN_DIR="${ROOT_DIR}/bin"
fi

mkdir -p "${INIT_DIR}"
install -m 0644 "${BRIDGE_RC}" "${INIT_DIR}/blood-droid-bridge.rc"
log "Installed ${INIT_DIR}/blood-droid-bridge.rc"

if [[ "${AUTO_BRIDGE_BIN}" -eq 1 && -z "${BRIDGE_BIN}" ]]; then
  IMG_ARCH=""
  app_proc="${BIN_DIR}/app_process64"
  if [[ -f "${app_proc}" ]] && command -v file >/dev/null 2>&1; then
    ap_info="$(file -b "${app_proc}" 2>/dev/null || true)"
    case "${ap_info}" in
      *ARM\ aarch64*|*aarch64*) IMG_ARCH="arm64" ;;
      *x86-64*|*x86_64*)        IMG_ARCH="x86_64" ;;
    esac
  fi
  if [[ -z "${IMG_ARCH}" && -f "${PROP_FILE}" ]]; then
    abi="$(awk -F= '/^ro\.product\.cpu\.abi=/{print $2; exit}' "${PROP_FILE}" | tr -d '\r')"
    case "${abi}" in
      arm64-v8a*) IMG_ARCH="arm64" ;;
      x86_64*)    IMG_ARCH="x86_64" ;;
    esac
  fi
  if [[ "${IMG_ARCH}" == "arm64" && -f "${REPO_ROOT}/bridge/build/blood-droid-bridge-android-arm64" ]]; then
    BRIDGE_BIN="${REPO_ROOT}/bridge/build/blood-droid-bridge-android-arm64"
  elif [[ "${IMG_ARCH}" == "x86_64" && -f "${REPO_ROOT}/bridge/build/blood-droid-bridge-android-x86_64" ]]; then
    BRIDGE_BIN="${REPO_ROOT}/bridge/build/blood-droid-bridge-android-x86_64"
  elif [[ -n "${IMG_ARCH}" ]]; then
    log "WARN: detected image arch '${IMG_ARCH}' but matching bridge binary not found under ${REPO_ROOT}/bridge/build"
  fi
fi

if [[ -n "${BRIDGE_BIN}" ]]; then
  mkdir -p "${BIN_DIR}"
  install -m 0755 "${BRIDGE_BIN}" "${BIN_DIR}/blood-droid-bridge"
  log "Installed ${BIN_DIR}/blood-droid-bridge"
fi

if [[ -f "${PROP_FILE}" ]]; then
  {
    printf '\n# blood-droid headless Wayland overrides\n'
    printf 'ro.hardware.gralloc=default\n'
    printf 'ro.hardware.hwcomposer=waydroid\n'
    printf 'persist.waydroid.multi_windows=false\n'
    printf 'waydroid.wayland_display=wayland-0\n'
    printf 'waydroid.xdg_runtime_dir=/run/blood-droid\n'
    printf 'ro.sf.lcd_density=%s\n' "${LCD_DENSITY}"
    printf 'debug.sf.nobootanimation=1\n'
    printf 'waydroid.stub_sensors_hal=1\n'
    printf 'sys.use_memfd=true\n'
    printf 'ro.hardware.egl=angle\n'
    printf 'ro.hardware.vulkan=pastel\n'
    printf 'debug.renderengine.backend=skiagl\n'
    printf 'service.sf.prime_shader_cache=0\n'
    printf 'ro.surface_flinger.use_color_management=false\n'
    printf 'ro.surface_flinger.has_HDR_display=false\n'
  } >> "${PROP_FILE}"
  log "Updated ${PROP_FILE}"
else
  log "WARN: ${PROP_FILE} not found; creating minimal build.prop override"
  {
    printf '# blood-droid headless Wayland overrides\n'
    printf 'ro.hardware.gralloc=default\n'
    printf 'ro.hardware.hwcomposer=waydroid\n'
    printf 'persist.waydroid.multi_windows=false\n'
    printf 'waydroid.wayland_display=wayland-0\n'
    printf 'waydroid.xdg_runtime_dir=/run/blood-droid\n'
    printf 'ro.sf.lcd_density=%s\n' "${LCD_DENSITY}"
    printf 'debug.sf.nobootanimation=1\n'
    printf 'waydroid.stub_sensors_hal=1\n'
    printf 'sys.use_memfd=true\n'
    printf 'ro.hardware.egl=angle\n'
    printf 'ro.hardware.vulkan=pastel\n'
    printf 'debug.renderengine.backend=skiagl\n'
    printf 'service.sf.prime_shader_cache=0\n'
    printf 'ro.surface_flinger.use_color_management=false\n'
    printf 'ro.surface_flinger.has_HDR_display=false\n'
  } > "${PROP_FILE}"
fi

mkdir -p "$(dirname "${OUTPUT_IMG}")"
if [[ "${FORMAT}" == "squashfs" ]]; then
  need_cmd mksquashfs
  log "Packing squashfs -> ${OUTPUT_IMG}"
  rm -f "${OUTPUT_IMG}"
  mksquashfs "${ROOT_DIR}" "${OUTPUT_IMG}" -comp zstd -Xcompression-level 9 -noappend -quiet
else
  need_cmd mkfs.ext4
  log "Packing ext4 -> ${OUTPUT_IMG}"
  size_kb="$(du -sk "${ROOT_DIR}" | awk '{print $1}')"
  img_mb=$(( (size_kb * 115 / 100) / 1024 + 32 ))
  rm -f "${OUTPUT_IMG}"
  truncate -s "${img_mb}M" "${OUTPUT_IMG}"
  mkfs.ext4 -q -F -d "${ROOT_DIR}" -L blooddroid_sys "${OUTPUT_IMG}"
fi

AFTER_BYTES="$(file_size_bytes "${OUTPUT_IMG}")"
SAVED_BYTES=$((BEFORE_BYTES - AFTER_BYTES))
log "Before : $(human_size "${BEFORE_BYTES}")"
log "After  : $(human_size "${AFTER_BYTES}")"
if [[ "${BEFORE_BYTES}" -gt 0 ]]; then
  PCT=$(( SAVED_BYTES * 100 / BEFORE_BYTES ))
  log "Saved  : $(human_size "${SAVED_BYTES}") (${PCT}%)"
fi
log "Done: ${OUTPUT_IMG}"
