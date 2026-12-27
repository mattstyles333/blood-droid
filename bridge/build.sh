#!/usr/bin/env bash
# Build blood-droid-bridge for Linux x86_64 and for Android x86_64 + arm64
# (NDK clang when ANDROID_NDK_HOME is set, else static musl via `zig cc`).
#
#   build.sh [--require-android]     fail unless both Android binaries are built
#   build.sh --stage DIR BIN_DIR     assemble the release tarball layout in DIR
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SRC="${SCRIPT_DIR}/blood-droid-bridge.c"
OUT_DIR="${SCRIPT_DIR}/build"
CFLAGS=(-Wall -Wextra -Werror -O2)

REQUIRE_ANDROID=0
case "${1:-}" in
  "") ;;
  --require-android) REQUIRE_ANDROID=1 ;;
  --stage)
    [[ $# -eq 3 ]] || { echo "usage: build.sh --stage DIR BIN_DIR" >&2; exit 2; }
    STAGE="$2"
    BIN_DIR="$3"
    mkdir -p "${STAGE}/bridge/build"
    cp "${BIN_DIR}/blood-droid" "${BIN_DIR}/blood-droid-tear" "${BIN_DIR}/blood-droid-bridge" "${STAGE}/"
    cp "${BIN_DIR}/blood-droid-bridge-android-x86_64" "${BIN_DIR}/blood-droid-bridge-android-arm64" "${STAGE}/bridge/build/"
    cp "${SCRIPT_DIR}/blood-droid-bridge.rc" "${STAGE}/"
    cp "${SCRIPT_DIR}/blood-droid-bridge.rc" "${STAGE}/bridge/"
    cp -r "${REPO_ROOT}/scripts" "${REPO_ROOT}/examples" "${REPO_ROOT}/README.md" "${REPO_ROOT}/docs" "${STAGE}/"
    rm -rf "${STAGE}/examples/demo-apk/build"
    exit 0 ;;
  *) echo "usage: build.sh [--require-android | --stage DIR BIN_DIR]" >&2; exit 2 ;;
esac

mkdir -p "${OUT_DIR}"
rm -f "${OUT_DIR}/blood-droid-bridge-android-arm64" "${OUT_DIR}/blood-droid-bridge-android-x86_64"

# Pick host C compiler.
HOST_CC="${CC:-}"
if [[ -z "${HOST_CC}" ]]; then
  if command -v clang >/dev/null 2>&1; then
    HOST_CC="clang"
  elif [[ -x "${HOME}/.local/opt/blood-env/clang" ]]; then
    HOST_CC="${HOME}/.local/opt/blood-env/clang"
  else
    HOST_CC="cc"
  fi
fi

maybe_file() {
  if command -v file >/dev/null 2>&1; then
    file "$1"
  fi
}

echo "[build] Linux x86_64 (${HOST_CC})..."
"${HOST_CC}" "${CFLAGS[@]}" "${SRC}" -o "${OUT_DIR}/blood-droid-bridge-linux-x86_64"
maybe_file "${OUT_DIR}/blood-droid-bridge-linux-x86_64"

ZIG="${ZIG_BIN:-$(command -v zig || true)}"
NDK_HOME="${ANDROID_NDK_HOME:-}"
if [[ -z "${NDK_HOME}" && -z "${ZIG}" ]]; then
  NDK_BASE="${ANDROID_HOME:-${HOME}/.android-sdk}/ndk"
  if [[ -d "${NDK_BASE}" ]]; then
    NDK_HOME="$(ls -1d "${NDK_BASE}"/* 2>/dev/null | sort -V | tail -n 1 || true)"
  fi
fi

# build_android NAME CC [ARGS...]
build_android() {
  local out="${OUT_DIR}/blood-droid-bridge-android-$1"
  shift
  echo "[build] Android ${out##*-} ($*)..."
  "$@" "${CFLAGS[@]}" "${SRC}" -o "${out}"
  maybe_file "${out}"
}

if [[ -n "${NDK_HOME}" ]]; then
  NDK_BIN="${NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin"
  build_android arm64 "${NDK_BIN}/aarch64-linux-android29-clang" -static
  build_android x86_64 "${NDK_BIN}/x86_64-linux-android29-clang" -static
elif [[ -n "${ZIG}" ]]; then
  build_android arm64 "${ZIG}" cc -target aarch64-linux-musl -static
  build_android x86_64 "${ZIG}" cc -target x86_64-linux-musl -static
elif [[ "${REQUIRE_ANDROID}" -eq 1 ]]; then
  echo "[build] ERROR: --require-android needs ANDROID_NDK_HOME or zig" >&2
  exit 1
else
  echo "[build] neither NDK nor zig found; built Linux host binary only"
fi
