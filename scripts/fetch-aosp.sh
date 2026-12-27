#!/usr/bin/env bash
# fetch-aosp.sh — Download and verify official Waydroid LineageOS 20.0
# system.img and vendor.img from Waydroid OTA feeds.
#
# Usage:
#   fetch-aosp.sh [--arch x86_64|arm64] [--out DIR] [--dry-run]
#
# Options:
#   --arch ARCH    Target architecture: x86_64 (default) or arm64
#   --out DIR      Output directory for zips and extracted images (default: /tmp/blood-droid-aosp)
#   --dry-run      Fetch OTA metadata and print URLs/sizes/hashes without downloading
#   -h, --help     Show this help and exit 0

set -euo pipefail

ARCH="x86_64"
OUT_DIR="/tmp/blood-droid-aosp"
DRY_RUN=0

usage() {
  sed -n '2,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

log() {
  printf '[fetch-aosp] %s\n' "$*"
}

die() {
  printf '[fetch-aosp] ERROR: %s\n' "$*" >&2
  exit 1
}

need_cmd() {
  command -v "$1" >/dev/null 2>&1 || die "required command not found: $1"
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --arch)
      [[ $# -ge 2 ]] || die "--arch requires x86_64 or arm64"
      ARCH="$2"; shift 2 ;;
    --out)
      [[ $# -ge 2 ]] || die "--out requires a directory path"
      OUT_DIR="$2"; shift 2 ;;
    --dry-run)
      DRY_RUN=1; shift ;;
    -h|--help)
      usage
      exit 0 ;;
    *)
      die "unknown option: $1 (try --help)" ;;
  esac
done

case "${ARCH}" in
  x86_64|arm64) ;;
  *) die "unsupported --arch: ${ARCH} (expected x86_64 or arm64)" ;;
esac

need_cmd curl
need_cmd unzip

parse_ota_json() {
  local json_file="$1"
  if command -v jq >/dev/null 2>&1; then
    jq -r '.response[0] | [.url // "", .filename // "", .id // "", (.size // "" | tostring)] | @tsv' "${json_file}"
  elif command -v python3 >/dev/null 2>&1; then
    python3 -c '
import json, sys
with open(sys.argv[1], "r", encoding="utf-8") as f:
    data = json.load(f)
r = data["response"][0]
print("\t".join([
    str(r.get("url", "")),
    str(r.get("filename", "")),
    str(r.get("id", "")),
    str(r.get("size", "")),
]))
' "${json_file}"
  else
    die "need jq or python3 to parse OTA JSON"
  fi
}

verify_sha256() {
  local file="$1"
  local expected="$2"
  if [[ ! "${expected}" =~ ^[0-9a-fA-F]{64}$ ]]; then
    printf '[fetch-aosp] ERROR: invalid or missing SHA-256 id '\''%s'\'' for %s\n' "${expected}" "$(basename "${file}")" >&2
    return 1
  fi
  local actual
  if command -v sha256sum >/dev/null 2>&1; then
    actual="$(sha256sum "${file}" | awk '{print $1}')"
  elif command -v shasum >/dev/null 2>&1; then
    actual="$(shasum -a 256 "${file}" | awk '{print $1}')"
  else
    die "need sha256sum or shasum to verify downloads"
  fi
  if [[ "${actual,,}" != "${expected,,}" ]]; then
    log "SHA-256 mismatch for $(basename "${file}"): expected ${expected}, got ${actual}"
    return 1
  fi
  log "SHA-256 verified for $(basename "${file}")"
  return 0
}

fetch_component() {
  local label="$1"
  local ota_url="$2"
  local img_name="$3"
  local zip_name="${label}.zip"
  local json_file
  json_file="$(mktemp -t "waydroid-${label}.XXXXXX.json")"
  trap "rm -f '${json_file}'" RETURN

  log "Fetching OTA metadata: ${ota_url}"
  curl -fsSL "${ota_url}" -o "${json_file}"

  local url filename expected_id size
  IFS=$'\t' read -r url filename expected_id size < <(parse_ota_json "${json_file}")
  [[ -n "${url}" ]] || die "failed to parse download URL from ${ota_url}"

  log "${label}: filename=${filename} size=${size} id=${expected_id}"
  log "${label}: url=${url}"

  if [[ "${DRY_RUN}" -eq 1 ]]; then
    return 0
  fi

  local zip_path="${OUT_DIR}/${zip_name}"
  local img_path="${OUT_DIR}/${img_name}"

  if [[ -f "${img_path}" && -s "${img_path}" && -f "${zip_path}" ]]; then
    if verify_sha256 "${zip_path}" "${expected_id}"; then
      log "${img_name} already present and ${zip_name} verified; skipping download and unzip"
      return 0
    fi
  fi

  local need_dl=1
  if [[ -f "${zip_path}" ]]; then
    if verify_sha256 "${zip_path}" "${expected_id}"; then
      need_dl=0
      log "${zip_name} already downloaded and verified"
    elif [[ "${size}" =~ ^[0-9]+$ ]] && (( $(stat -c '%s' "${zip_path}") >= size )); then
      log "Removing complete but wrong ${zip_path} before re-download"
      rm -f "${zip_path}"
    else
      log "Resuming partial ${zip_path}"
    fi
  fi

  if [[ "${need_dl}" -eq 1 ]]; then
    log "Downloading ${label} -> ${zip_path}"
    local resumed=0 rc=0
    [[ ! -f "${zip_path}" ]] || resumed=1
    curl -fSL -C - "${url}" -o "${zip_path}" || rc=$?
    # 33: the server cannot resume. Any other failure keeps the partial file.
    if [[ "${rc}" -ne 0 && "${rc}" -ne 33 ]]; then
      die "download failed (curl exit ${rc}); re-run to resume ${zip_path}"
    fi
    if [[ "${rc}" -ne 0 ]] || ! verify_sha256 "${zip_path}" "${expected_id}"; then
      rm -f "${zip_path}"
      [[ "${resumed}" -eq 1 ]] || die "SHA-256 verification failed for ${zip_path}"
      log "Resumed file was bad; downloading ${label} from the start"
      curl -fSL "${url}" -o "${zip_path}" || die "download failed; re-run to resume ${zip_path}"
      if ! verify_sha256 "${zip_path}" "${expected_id}"; then
        rm -f "${zip_path}"
        die "SHA-256 verification failed for ${zip_path}"
      fi
    fi
  fi

  log "Extracting ${img_name} from ${zip_path} -> ${OUT_DIR}/"
  # A stale image must not survive next to a newer verified zip.
  rm -f "${img_path}"
  unzip -p "${zip_path}" "${img_name}" >"${img_path}.tmp" || die "failed to extract ${img_name} from ${zip_path}"
  [[ -s "${img_path}.tmp" ]] || die "extracted ${img_name} is empty"
  mv -f "${img_path}.tmp" "${img_path}"
}

mkdir -p "${OUT_DIR}"

SYSTEM_OTA="https://ota.waydro.id/system/lineage/waydroid_${ARCH}/VANILLA.json"
VENDOR_OTA="https://ota.waydro.id/vendor/waydroid_${ARCH}/MAINLINE.json"

fetch_component "system" "${SYSTEM_OTA}" "system.img"
fetch_component "vendor" "${VENDOR_OTA}" "vendor.img"

if [[ "${DRY_RUN}" -eq 1 ]]; then
  log "DRY RUN complete."
else
  ls -lh "${OUT_DIR}/system.img" "${OUT_DIR}/vendor.img"
  log "Done: ${OUT_DIR}"
fi
