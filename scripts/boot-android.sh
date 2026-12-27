#!/usr/bin/env bash
set -euo pipefail

IMAGE=""
IMAGE_FS="squashfs"
VENDOR_IMG=""
BRIDGE_BIN=""
LCD_DENSITY=180
STRIP_WHITEOUTS=0
APK_PATH=""
APP_PKG=""
PKG=""
NO_TAP_DIFF=0
INTERRUPTED=0
RUN_PID=""
APP_ACT=".MainActivity"
BLOOD_DROID_BIN=""
OUT_DIR=""
BINDER_DIR="/dev/binderfs"
WIDTH=412
HEIGHT=915
TAP_X=""
TAP_Y=""
FULL_MODE=0
KEEP_RUNNING=0
CONTAINER_NAME="blood-droid-live-android-$$"
DAEMON_PID=""
TMP_WORKDIR=""
DATA_DIR=""
SHARE_DIR=""
ADB_PORT=""
GPU="auto"
CPUSET=""
FIREWALL_MODE="unrestricted"

usage() {
  cat <<'EOF'
Usage: boot-android.sh (--image <path.sqsh> | --system <system.img>) [options]

Boot and live-verify a blood-droid Android image inside a Docker container using
real host /dev/binderfs devices and a live host `blood-droid up` daemon. --full
loop-mounts the images read-only under OverlayFS (tmpfs upper dir); without loop
devices it extracts them into the container instead.

Options:
  --image <path.sqsh>    Path to stripped Android squashfs image
  --system <system.img>  Path to a stock ext4 system.img (--full only, instead of --image)
  --bridge-bin <bin>     Android blood-droid-bridge to inject in --full mode
                         (default: bridge/build/, built with bridge/build.sh if missing)
  --lcd-density <dpi>    Android display density (default: 180)
  --strip-whiteouts      Hide launchers, setup wizard and dialer with
                         OverlayFS whiteouts (--full; off by default)
  --vendor <vendor.img>  Path to LineageOS/Waydroid vendor.img (required for --full)
  --full                 Full Android 13 /init boot (SurfaceFlinger + hwcomposer.waydroid.so)
  --apk <path.apk>       Optional APK to install, launch, screenshot, and tap in --full mode
  --package <pkg>        Package name for --apk (default: auto from install reply or com.blooddroid.demo)
  --activity <act>       Activity name for --apk (default: .MainActivity)
  --width <W>            Display width (default: 412)
  --height <H>           Display height (default: 915)
  --tap-x <X>            Tap X coordinate in --full mode (default: width/2)
  --tap-y <Y>            Tap Y coordinate in --full mode (default: height/4)
  --data-dir <dir>       Persistent host directory mounted as Android /data (--full)
  --share-dir <dir>      Host directory mounted at /mnt/shared inside Android (--full)
  --adb-port <port>      Publish adbd on 127.0.0.1:<port> only (--full); adbd does
                         not authenticate, so any local user can connect
  --firewall <mode>      unrestricted (default) | strict; strict is passed to
                         `blood-droid up --firewall strict`
  --gpu <mode>           auto | swiftshader | host; host and auto pass /dev/dri through
                         when present (rendering stays software ANGLE/SwiftShader)
  --cpuset <list>        Pin the container with docker --cpuset-cpus
  --keep-running         Keep the daemon (and, with --full, the container) running
                         after checks pass; teardown commands are printed
  --no-tap-diff          Do not fail if the --apk tap leaves the screen unchanged
  --bin <bin>            Path to prebuilt `blood-droid` binary (default: build via ./tools/blood.sh)
  --out-dir <dir>        Output directory for logs and rendered frames (default: a
                         temporary one, removed on exit unless --keep-running)
  --binder-dir <dir>     Host binderfs directory (default: /dev/binderfs)
  --help                 Show this help and exit
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --image)
      [[ $# -ge 2 ]] || { echo "error: --image requires a value" >&2; exit 2; }
      IMAGE="$2"
      shift 2
      ;;
    --system)
      [[ $# -ge 2 ]] || { echo "error: --system requires a value" >&2; exit 2; }
      IMAGE="$2"
      IMAGE_FS="ext4"
      shift 2
      ;;
    --bridge-bin)
      [[ $# -ge 2 ]] || { echo "error: --bridge-bin requires a value" >&2; exit 2; }
      BRIDGE_BIN="$2"
      shift 2
      ;;
    --lcd-density)
      [[ $# -ge 2 ]] || { echo "error: --lcd-density requires a value" >&2; exit 2; }
      LCD_DENSITY="$2"
      shift 2
      ;;
    --strip-whiteouts)
      STRIP_WHITEOUTS=1
      shift
      ;;
    --vendor)
      [[ $# -ge 2 ]] || { echo "error: --vendor requires a value" >&2; exit 2; }
      VENDOR_IMG="$2"
      shift 2
      ;;
    --full)
      FULL_MODE=1
      shift
      ;;
    --apk)
      [[ $# -ge 2 ]] || { echo "error: --apk requires a value" >&2; exit 2; }
      APK_PATH="$2"
      shift 2
      ;;
    --package)
      [[ $# -ge 2 ]] || { echo "error: --package requires a value" >&2; exit 2; }
      APP_PKG="$2"
      shift 2
      ;;
    --activity)
      [[ $# -ge 2 ]] || { echo "error: --activity requires a value" >&2; exit 2; }
      APP_ACT="$2"
      shift 2
      ;;
    --width)
      [[ $# -ge 2 ]] || { echo "error: --width requires a value" >&2; exit 2; }
      WIDTH="$2"
      shift 2
      ;;
    --height)
      [[ $# -ge 2 ]] || { echo "error: --height requires a value" >&2; exit 2; }
      HEIGHT="$2"
      shift 2
      ;;
    --tap-x)
      [[ $# -ge 2 ]] || { echo "error: --tap-x requires a value" >&2; exit 2; }
      TAP_X="$2"
      shift 2
      ;;
    --tap-y)
      [[ $# -ge 2 ]] || { echo "error: --tap-y requires a value" >&2; exit 2; }
      TAP_Y="$2"
      shift 2
      ;;
    --data-dir|--share-dir|--adb-port|--gpu|--cpuset|--firewall)
      [[ $# -ge 2 ]] || { echo "error: $1 requires a value" >&2; exit 2; }
      case "$1" in
        --data-dir) DATA_DIR="$2" ;;
        --share-dir) SHARE_DIR="$2" ;;
        --adb-port) ADB_PORT="$2" ;;
        --gpu) GPU="$2" ;;
        --cpuset) CPUSET="$2" ;;
        --firewall) FIREWALL_MODE="$2" ;;
      esac
      shift 2
      ;;
    --firewall=*)
      FIREWALL_MODE="${1#*=}"
      shift
      ;;
    --no-tap-diff)
      NO_TAP_DIFF=1
      shift
      ;;
    --keep-running)
      KEEP_RUNNING=1
      shift
      ;;
    --bin)
      [[ $# -ge 2 ]] || { echo "error: --bin requires a value" >&2; exit 2; }
      BLOOD_DROID_BIN="$2"
      shift 2
      ;;
    --out-dir)
      [[ $# -ge 2 ]] || { echo "error: --out-dir requires a value" >&2; exit 2; }
      OUT_DIR="$2"
      shift 2
      ;;
    --binder-dir)
      [[ $# -ge 2 ]] || { echo "error: --binder-dir requires a value" >&2; exit 2; }
      BINDER_DIR="$2"
      shift 2
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    *)
      echo "error: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

number_in() { # flag value min max
  if [[ ! "$2" =~ ^[0-9]{1,5}$ ]] || (( 10#$2 < $3 || 10#$2 > $4 )); then
    echo "error: $1 must be a number in $3..$4, got: $2" >&2
    exit 2
  fi
}
number_in --width "$WIDTH" 16 8192
number_in --height "$HEIGHT" 16 8192
WIDTH=$((10#$WIDTH))
HEIGHT=$((10#$HEIGHT))
number_in --lcd-density "$LCD_DENSITY" 1 2000
[[ -z "$TAP_X" ]] || number_in --tap-x "$TAP_X" 0 $((WIDTH - 1))
[[ -z "$TAP_Y" ]] || number_in --tap-y "$TAP_Y" 0 $((HEIGHT - 1))
[[ -z "$ADB_PORT" ]] || number_in --adb-port "$ADB_PORT" 1 65535
if [[ "$FULL_MODE" -ne 1 ]]; then
  for pair in "--data-dir=$DATA_DIR" "--share-dir=$SHARE_DIR" "--adb-port=$ADB_PORT" "--apk=$APK_PATH"; do
    if [[ -n "${pair#*=}" ]]; then
      echo "error: ${pair%%=*} needs --full" >&2
      exit 2
    fi
  done
fi
if [[ -n "$ADB_PORT" ]] && ! command -v python3 >/dev/null 2>&1; then
  echo "error: --adb-port needs python3 for the adb handshake check" >&2
  exit 1
fi

if [[ -z "$IMAGE" ]]; then
  echo "error: --image <path.sqsh> or --system <system.img> is required" >&2
  usage >&2
  exit 2
fi
if [[ ! -f "$IMAGE" ]]; then
  echo "error: image not found: $IMAGE" >&2
  exit 1
fi
IMAGE="$(realpath "$IMAGE")"
TAP_X="${TAP_X:-$((WIDTH / 2))}"
TAP_Y="${TAP_Y:-$((HEIGHT / 4))}"
case "$FIREWALL_MODE" in
  unrestricted|strict) ;;
  *) echo "error: --firewall must be unrestricted or strict" >&2; exit 2 ;;
esac
if [[ "$IMAGE_FS" == "ext4" && "$FULL_MODE" -ne 1 ]]; then
  echo "error: --system needs --full" >&2
  exit 2
fi

if [[ "$FULL_MODE" -eq 1 ]]; then
  if [[ -z "$VENDOR_IMG" ]]; then
    echo "error: --vendor <vendor.img> is required with --full" >&2
    exit 2
  fi
  if [[ ! -f "$VENDOR_IMG" ]]; then
    echo "error: vendor image not found: $VENDOR_IMG" >&2
    exit 1
  fi
  VENDOR_IMG="$(realpath "$VENDOR_IMG")"
fi

if [[ -n "$APK_PATH" ]]; then
  if [[ ! -f "$APK_PATH" ]]; then
    echo "error: apk not found: $APK_PATH" >&2
    exit 1
  fi
  APK_PATH="$(realpath "$APK_PATH")"
fi

DOCKER_EXTRA=()
if [[ -n "$CPUSET" ]]; then
  DOCKER_EXTRA+=(--cpuset-cpus "$CPUSET")
fi
case "$GPU" in
  swiftshader) ;;
  auto|host)
    if compgen -G '/dev/dri/renderD*' >/dev/null; then
      DOCKER_EXTRA+=(--device /dev/dri)
    elif [[ "$GPU" == "host" ]]; then
      echo "error: --gpu host needs /dev/dri/renderD*" >&2
      exit 1
    fi
    ;;
  *) echo "error: --gpu must be auto, swiftshader or host" >&2; exit 2 ;;
esac
FULL_EXTRA=()
if [[ -n "$DATA_DIR" ]]; then
  mkdir -p "$DATA_DIR"
  DATA_DIR="$(realpath "$DATA_DIR")"
  # The container chowns this directory to 1000:1000 and Android writes all over it.
  # 1000 with mode 0771 is what an earlier boot leaves; uid 1000 alone is often the caller.
  if [[ ! -e "${DATA_DIR}/.blood-droid-data" && ! -e "${DATA_DIR}/.blood-droid-data.lock" &&
        "$(stat -c '%u:%a' "$DATA_DIR")" != "1000:771" ]]; then
    if ! entries="$(ls -A "$DATA_DIR")" || [[ -n "$entries" ]]; then
      echo "error: --data-dir ${DATA_DIR} is not empty and is not a blood-droid data directory" >&2
      echo "       use an empty directory (or create ${DATA_DIR}/.blood-droid-data to adopt this one)" >&2
      exit 1
    fi
  fi
  if ! command -v flock >/dev/null 2>&1; then
    echo "error: --data-dir needs flock (util-linux)" >&2
    exit 1
  fi
  FULL_EXTRA+=(-v "${DATA_DIR}:/android-data" --label "blood-droid.data-dir=${DATA_DIR}")
fi
if [[ -n "$SHARE_DIR" ]]; then
  mkdir -p "$SHARE_DIR"
  FULL_EXTRA+=(-v "$(realpath "$SHARE_DIR"):/android-share")
fi
if [[ -n "$ADB_PORT" ]]; then
  FULL_EXTRA+=(-p "127.0.0.1:${ADB_PORT}:5555" -e "ADB_TCP=1")
  echo "[boot-android] NOTE: unauthenticated adb on 127.0.0.1:${ADB_PORT} (localhost only; any local user can connect)"
fi

for dev in binder hwbinder vndbinder; do
  if [[ ! -e "${BINDER_DIR}/${dev}" ]]; then
    echo "error: binder device missing: ${BINDER_DIR}/${dev}" >&2
    echo "       run scripts/host-setup.sh --apply to mount binderfs" >&2
    exit 1
  fi
done

if ! command -v docker >/dev/null 2>&1; then
  echo "error: docker is not installed or not in PATH" >&2
  exit 1
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

TMP_WORKDIR="$(mktemp -d "${TMPDIR:-/tmp}/blood-droid-boot-android.XXXXXX")"
TEMP_NOTE=""

cleanup() {
  local rc=$?
  trap '' INT TERM
  set +e
  if [[ "$KEEP_RUNNING" -eq 1 && "$rc" -eq 0 && "$INTERRUPTED" -eq 0 ]]; then
    echo "[boot-android] --keep-running set: daemon_pid=${DAEMON_PID} is still running (artifacts in ${TMP_WORKDIR})"
    echo "[boot-android] to tear down:"
    printf '  %q down --run-dir %q\n' "$BLOOD_DROID_BIN" "$RUN_DIR"
    if [[ "$FULL_MODE" -eq 1 ]]; then
      printf '  docker rm -f %q\n' "$CONTAINER_NAME"
    fi
    printf '  rm -rf %q\n' "$TMP_WORKDIR"
    exit 0
  fi
  docker rm -f "$CONTAINER_NAME" >/dev/null 2>&1
  if [[ -n "$RUN_PID" ]]; then
    kill "$RUN_PID" >/dev/null 2>&1
  fi
  if [[ -n "$DAEMON_PID" ]] && kill -0 "$DAEMON_PID" >/dev/null 2>&1; then
    if [[ -x "$BLOOD_DROID_BIN" ]] && [[ -S "${CTRL_SOCK:-}" ]]; then
      timeout 10 "$BLOOD_DROID_BIN" down --run-dir "$RUN_DIR" >/dev/null 2>&1
    fi
    kill "$DAEMON_PID" >/dev/null 2>&1
    wait "$DAEMON_PID" >/dev/null 2>&1
  fi
  if [[ -n "$TMP_WORKDIR" ]] && [[ -d "$TMP_WORKDIR" ]]; then
    rm -rf "$TMP_WORKDIR"
    [[ -z "$TEMP_NOTE" ]] || echo "[boot-android] removed temporary artifacts (pass --out-dir to keep logs and frames)"
  fi
  exit "$rc"
}
on_signal() {
  INTERRUPTED=1
  exit "$1"
}
trap cleanup EXIT
trap 'on_signal 130' INT
trap 'on_signal 143' TERM

if [[ -z "$OUT_DIR" ]]; then
  OUT_DIR="${TMP_WORKDIR}/out"
  TEMP_NOTE=" (temporary)"
  if [[ "$KEEP_RUNNING" -eq 1 ]]; then
    echo "[boot-android] no --out-dir: artifacts are temporary, kept only if the checks pass"
  else
    echo "[boot-android] no --out-dir: artifacts are temporary and removed on exit"
  fi
fi
mkdir -p "$OUT_DIR" "${OUT_DIR}/frames" "${TMP_WORKDIR}/run"
OUT_DIR="$(realpath "$OUT_DIR")"
RUN_DIR="$(realpath "${TMP_WORKDIR}/run")"
chmod 0755 "$RUN_DIR"

if [[ -z "$BLOOD_DROID_BIN" ]]; then
  BLOOD_DROID_BIN="${TMP_WORKDIR}/blood-droid"
  echo "[boot-android] building blood-droid -> ${BLOOD_DROID_BIN}"
  (cd "$REPO_ROOT" && ./tools/blood.sh build droid_cli.main -o "$BLOOD_DROID_BIN")
elif [[ ! -f "$BLOOD_DROID_BIN" || ! -x "$BLOOD_DROID_BIN" ]]; then
  echo "error: --bin is not executable: $BLOOD_DROID_BIN" >&2
  exit 1
fi
BLOOD_DROID_BIN="$(realpath "$BLOOD_DROID_BIN")"

HELPER_DOCKERFILE="${REPO_ROOT}/scripts/bench-android-helper.Dockerfile"
# Tagged by content, so an edited Dockerfile is rebuilt.
HELPER_IMAGE="blood-droid-bench-helper:$(sha256sum "$HELPER_DOCKERFILE" | cut -c1-12)"
if [[ "$FULL_MODE" -eq 1 ]]; then
  if ! docker image inspect "$HELPER_IMAGE" >/dev/null 2>&1; then
    echo "[boot-android] building helper image ${HELPER_IMAGE} (once)"
    mkdir -p "${TMP_WORKDIR}/helper-ctx"
    docker build -q -t "$HELPER_IMAGE" -f "$HELPER_DOCKERFILE" \
      "${TMP_WORKDIR}/helper-ctx" >/dev/null
  fi
  if [[ -n "$DATA_DIR" ]]; then
    DATA_LOCK="${DATA_DIR}/.blood-droid-data.lock"
    if [[ ! -e "$DATA_LOCK" ]]; then
      # An earlier boot may have left the directory owned by uid 1000, unwritable for us.
      (umask 022 && : >>"${DATA_DIR}/.blood-droid-data" && : >>"$DATA_LOCK") 2>/dev/null ||
        docker run --rm --network none -v "${DATA_DIR}:/d" "$HELPER_IMAGE" \
          sh -c 'umask 022; touch /d/.blood-droid-data /d/.blood-droid-data.lock'
    fi
    # fd 9 is inherited by the daemon, so the lock lasts as long as it does.
    exec 9<"$DATA_LOCK"
    if ! flock -n 9 || [[ -n "$(docker ps -q --filter "label=blood-droid.data-dir=${DATA_DIR}")" ]]; then
      echo "error: --data-dir ${DATA_DIR} is in use by another blood-droid boot" >&2
      exit 1
    fi
  fi
  if [[ -z "$BRIDGE_BIN" ]]; then
    BRIDGE_BIN="${REPO_ROOT}/bridge/build/blood-droid-bridge-android-x86_64"
    if [[ ! -x "$BRIDGE_BIN" ]]; then
      "${REPO_ROOT}/bridge/build.sh" --require-android >&2
    fi
  fi
  [[ -x "$BRIDGE_BIN" ]] || { echo "error: bridge binary not executable: $BRIDGE_BIN" >&2; exit 1; }
  BRIDGE_BIN="$(realpath "$BRIDGE_BIN")"
  # Loop devices are attached by mount(8) with autoclear, so they detach even if
  # the container is killed. Without /dev/loop-control the images are extracted.
  if [[ -c /dev/loop-control ]]; then
    FULL_EXTRA+=(--device /dev/loop-control --device-cgroup-rule='b 7:* rmw')
  fi
fi

WAYLAND_SOCK="${RUN_DIR}/wayland-0"
BRIDGE_SOCK="${RUN_DIR}/bridge.sock"
CTRL_SOCK="${RUN_DIR}/ctrl.sock"
DAEMON_LOG="${OUT_DIR}/blood-droid.log"

start_daemon() {
  if [[ "$FIREWALL_MODE" == "strict" ]]; then
    set -- "$@" --firewall strict
  fi
  echo "[boot-android] starting live host blood-droid (${WIDTH}x${HEIGHT}, ${WAYLAND_SOCK}, ${BRIDGE_SOCK}; $*)"
  "$BLOOD_DROID_BIN" up "$@" --width "$WIDTH" --height "$HEIGHT" --run-dir "$RUN_DIR" >"$DAEMON_LOG" 2>&1 &
  DAEMON_PID=$!

  waited=0
  while [[ ! -S "$WAYLAND_SOCK" || ! -S "$BRIDGE_SOCK" ]]; do
    if ! kill -0 "$DAEMON_PID" >/dev/null 2>&1; then
      echo "error: host blood-droid exited early. Log:" >&2
      cat "$DAEMON_LOG" >&2 || true
      exit 1
    fi
    if [[ "$waited" -ge 100 ]]; then
      echo "error: timed out waiting for blood-droid sockets" >&2
      cat "$DAEMON_LOG" >&2 || true
      exit 1
    fi
    sleep 0.1
    waited=$((waited + 1))
  done
  chmod 0755 "$RUN_DIR" 2>/dev/null || true
  chmod 0600 "$CTRL_SOCK" 2>/dev/null || true
  chmod 0666 "$WAYLAND_SOCK" "$BRIDGE_SOCK" 2>/dev/null || true
  echo "[boot-android] host blood-droid ready (pid=${DAEMON_PID})"
}

if [[ "$FULL_MODE" -eq 1 ]]; then
  echo "[boot-android] FULL mode: launching LineageOS 20.0 /init container ${CONTAINER_NAME}"

  uptime_now() { cut -d' ' -f1 /proc/uptime; }
  since() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.2f", b - a }'; }
  T_RUN="$(uptime_now)"
  docker run -d \
    --name "$CONTAINER_NAME" \
    --label blood-droid.managed=1 \
    --security-opt apparmor=unconfined \
    --security-opt seccomp=unconfined \
    --cap-add=SYS_ADMIN \
    --cap-add=SYS_CHROOT \
    --cap-add=SYS_PTRACE \
    --cap-add=SETUID \
    --cap-add=SETGID \
    --cap-add=CHOWN \
    --cap-add=DAC_OVERRIDE \
    --cap-add=DAC_READ_SEARCH \
    --cap-add=FOWNER \
    --cap-add=FSETID \
    --cap-add=SYS_RESOURCE \
    --cap-add=SYS_NICE \
    --cap-add=NET_ADMIN \
    --cap-add=NET_RAW \
    --cap-add=KILL \
    --cap-add=MKNOD \
    --cap-add=AUDIT_WRITE \
    --cap-add=AUDIT_CONTROL \
    --cap-add=SETPCAP \
    --cap-add=SYSLOG \
    --cap-add=BLOCK_SUSPEND \
    --cap-add=WAKE_ALARM \
    --cap-add=SYS_BOOT \
    --cap-add=IPC_LOCK \
    --cap-add=IPC_OWNER \
    --cap-add=NET_BIND_SERVICE \
    --cap-add=NET_BROADCAST \
    --cap-add=SYS_TIME \
    --cap-add=MAC_ADMIN \
    --cap-add=MAC_OVERRIDE \
    --cap-add=PERFMON \
    --cap-add=BPF \
    --cap-add=CHECKPOINT_RESTORE \
    --cap-add=SYS_RAWIO \
    --device-cgroup-rule='c 237:* rmw' \
    "${DOCKER_EXTRA[@]}" \
    "${FULL_EXTRA[@]}" \
    --device "${BINDER_DIR}/binder:/dev/host-binder" \
    -v "${IMAGE}:/mnt/system.src:ro" \
    -v "${VENDOR_IMG}:/mnt/vendor.img:ro" \
    -v "${BRIDGE_BIN}:/mnt/bridge-bin:ro" \
    -v "${REPO_ROOT}/bridge/blood-droid-bridge.rc:/mnt/bridge.rc:ro" \
    -v "${RUN_DIR}:/run/blood-droid" \
    -e "IMAGE_FS=${IMAGE_FS}" \
    -e "LCD_DENSITY=${LCD_DENSITY}" \
    -e "STRIP_WHITEOUTS=${STRIP_WHITEOUTS}" \
    -e "DISPLAY_WIDTH=${WIDTH}" \
    -e "DISPLAY_HEIGHT=${HEIGHT}" \
    "$HELPER_IMAGE" \
    bash -c '
set -euo pipefail

ROOTFS=/rootfs
mkdir -p /android-data /android-meta "$ROOTFS" /ovl /lower/system /lower/vendor
# /ovl holds the OverlayFS upper dirs; the images below stay read-only.
mount -t tmpfs tmpfs /ovl -o mode=0755
if [[ -c /dev/loop-control ]]; then
  for i in $(seq 0 255); do
    [[ -e /dev/loop$i ]] || mknod "/dev/loop$i" b 7 "$i" || true
  done
fi

overlay() { # lower dest name
  mkdir -p "/ovl/$3/upper" "/ovl/$3/work"
  mount -t overlay overlay -o "lowerdir=$1,upperdir=/ovl/$3/upper,workdir=/ovl/$3/work" "$2"
}

if mount -t "$IMAGE_FS" -o ro,loop /mnt/system.src /lower/system; then
  echo "[container] loop-mounted system image (${IMAGE_FS}, read-only) + overlayfs"
  overlay /lower/system "$ROOTFS" system
else
  echo "[container] WARN: no loop mount; extracting system image"
  if [[ "$IMAGE_FS" == "squashfs" ]]; then
    unsquashfs -q -f -d "$ROOTFS" /mnt/system.src
  else
    debugfs -R "rdump / ${ROOTFS}" /mnt/system.src >/dev/null
  fi
fi

mkdir -p "$ROOTFS/vendor"
if mount -t ext4 -o ro,loop /mnt/vendor.img /lower/vendor; then
  overlay /lower/vendor "$ROOTFS/vendor" vendor
else
  echo "[container] WARN: no loop mount; extracting vendor.img"
  debugfs -R "rdump / ${ROOTFS}/vendor" /mnt/vendor.img >/dev/null
fi
chmod 0755 "$ROOTFS/vendor"

install -m 0755 /mnt/bridge-bin "$ROOTFS/system/bin/blood-droid-bridge"
install -m 0644 /mnt/bridge.rc "$ROOTFS/system/etc/init/blood-droid-bridge.rc"

if [[ "$STRIP_WHITEOUTS" == "1" ]]; then
  for part in system/system_ext system system/product; do
    for app in TrebuchetQuickStep Trebuchet Launcher3QuickStep Launcher3 LineageSetupWizard SetupWizard Dialer; do
      if [[ -d "$ROOTFS/$part/priv-app/$app" ]]; then
        rm -rf "$ROOTFS/$part/priv-app/$app"
        echo "[container] whiteout: $part/priv-app/$app"
      fi
    done
  done
fi

cat >> "$ROOTFS/vendor/build.prop" <<PROPS

# blood-droid full Wayland + software EGL/Vulkan overrides
debug.sf.nobootanimation=1
ro.vndk.lite=true
ro.opengles.version=196610
ro.sf.lcd_density=${LCD_DENSITY}
ro.debuggable=0
waydroid.stub_sensors_hal=1
sys.use_memfd=true
ro.hardware.gralloc=default
ro.hardware.egl=angle
ro.hardware.vulkan=pastel
ro.hardware.hwcomposer=waydroid
debug.renderengine.backend=skiagl
service.sf.prime_shader_cache=0
ro.surface_flinger.use_color_management=false
ro.surface_flinger.has_HDR_display=false
persist.waydroid.no_presentation=true
persist.waydroid.multi_windows=false
persist.waydroid.use_subsurface=false
persist.waydroid.no_background_subsurface=true
persist.waydroid.width=${DISPLAY_WIDTH}
persist.waydroid.height=${DISPLAY_HEIGHT}
waydroid.display_width=${DISPLAY_WIDTH}
waydroid.display_height=${DISPLAY_HEIGHT}
waydroid.xdg_runtime_dir=/run/blood-droid
waydroid.wayland_display=wayland-0
waydroid.active_apps=Waydroid
PROPS

if [[ "${ADB_TCP:-}" == "1" ]]; then
  echo "service.adb.tcp.port=5555" >> "$ROOTFS/vendor/build.prop"
fi

# Make rootfs a real mount point for pivot_root (the overlay already is one; a plain
# bind over it would hide the vendor overlay)
mount --make-rprivate /
# Recursive, so a vendor overlay survives when only the system loop mount failed.
mountpoint -q "$ROOTFS" || mount --rbind "$ROOTFS" "$ROOTFS"

# Create runtime directories
for d in data metadata mnt storage tmp linkerconfig dev proc sys run/blood-droid apex; do
  mkdir -p "$ROOTFS/$d"
done

# Writable mounts so Android post-fs RO remount of / keeps runtime partitions writable
if ! mountpoint -q /android-data; then
  mount -t tmpfs tmpfs /android-data
fi
mkdir -p /android-data/cache
chown 1000:1000 /android-data
chmod 0771 /android-data
chmod 0770 /android-data/cache
mount --bind /android-data "$ROOTFS/data"
mount --bind /android-meta "$ROOTFS/metadata"
mount -t tmpfs tmpfs "$ROOTFS/mnt" -o mode=0755,uid=0,gid=1000
# Android init mounts its own /mnt, so stage the share outside it until booted
if [[ -d /android-share ]]; then
  mkdir -p "$ROOTFS/blood-share"
  mount --bind /android-share "$ROOTFS/blood-share"
fi
mount -t tmpfs tmpfs "$ROOTFS/storage" -o mode=0751,uid=0,gid=1028
mount -t tmpfs tmpfs "$ROOTFS/tmp" -o mode=1777
mount -t tmpfs tmpfs "$ROOTFS/linkerconfig" -o mode=0755

# Clean /dev tmpfs
mount -t tmpfs tmpfs "$ROOTFS/dev" -o mode=0755
mkdir -p "$ROOTFS/dev/pts" "$ROOTFS/dev/socket" "$ROOTFS/dev/input" "$ROOTFS/dev/shm" "$ROOTFS/dev/binderfs"
mount -t devpts devpts "$ROOTFS/dev/pts" -o mode=0620,gid=5 || true
for dev in null zero full random urandom tty; do
  : > "$ROOTFS/dev/$dev"
  mount --bind "/dev/$dev" "$ROOTFS/dev/$dev"
done
: > "$ROOTFS/dev/kmsg" && chmod 0666 "$ROOTFS/dev/kmsg"
ln -sf /dev/pts/ptmx "$ROOTFS/dev/ptmx" 2>/dev/null || true

# Isolated per-container binderfs
mount -t binder binder "$ROOTFS/dev/binderfs"
for dev in binder hwbinder vndbinder; do
  chmod 0666 "$ROOTFS/dev/binderfs/$dev"
  ln -sf "binderfs/$dev" "$ROOTFS/dev/$dev"
done

# Keep /dev/input default 0755 so Android 13 boots reliably to sys.boot_completed=1
# (no chmod 0777 or mkfifo before /init).

# Bind-mount blood-droid runtime sockets and mask ctrl.sock from inside Android
# The host daemon attaches to this container, so its sockets appear after start
for _i in $(seq 1 300); do
  [[ -S /run/blood-droid/ctrl.sock ]] && break
  sleep 0.1
done
mount --bind /run/blood-droid "$ROOTFS/run/blood-droid"
mount --bind /dev/null "$ROOTFS/run/blood-droid/ctrl.sock"

mount --bind /sys "$ROOTFS/sys" || true

# Bootstrap /apex/*
if [[ -d "$ROOTFS/system/apex" ]]; then
  for apex_dir in "$ROOTFS/system/apex/"*; do
    if [[ -d "$apex_dir" ]]; then
      apex_name="$(basename "$apex_dir")"
      mkdir -p "$ROOTFS/apex/$apex_name"
      mount --bind "$apex_dir" "$ROOTFS/apex/$apex_name"
    fi
  done
fi

mkdir -p "$ROOTFS/old_root"

# Boot /init second_stage as PID 1 via unshare + pivot_root, keep wrapper alive until .host_done
rm -f /run/blood-droid/.boot_completed /run/blood-droid/.host_done /run/blood-droid/.init_pid /run/blood-droid/.t_init /run/blood-droid/.t_boot
cut -d" " -f1 /proc/uptime > /run/blood-droid/.t_init
unshare --pid --fork --mount --uts bash -c "
  set -euo pipefail
  mount --make-rprivate /
  mount -t proc proc \"$ROOTFS/proc\"
  cd \"$ROOTFS\"
  pivot_root . old_root
  umount -l /old_root
  exec /init second_stage
" &
INIT_WRAP=$!

for _i in $(seq 1 1200); do
  INIT_PID="$(pgrep -P "$INIT_WRAP" | head -n1 || true)"
  if [[ -n "$INIT_PID" ]]; then
    bval="$(nsenter -t "$INIT_PID" -p -m /system/bin/getprop sys.boot_completed 2>/dev/null | tr -d "\r\n" || true)"
    if [[ "$bval" == "1" ]]; then
      cut -d" " -f1 /proc/uptime > /run/blood-droid/.t_boot
      if [[ -d /android-share ]]; then
        nsenter -t "$INIT_PID" -p -m /system/bin/sh -c "mkdir -p /mnt/shared && mount -o bind /blood-share /mnt/shared"
      fi
      echo "$INIT_PID" > /run/blood-droid/.init_pid
      touch /run/blood-droid/.boot_completed
      break
    fi
  fi
  if ! kill -0 "$INIT_WRAP" 2>/dev/null; then
    break
  fi
  sleep 0.1
done

if [[ ! -f /run/blood-droid/.boot_completed ]]; then
  echo "[container] Android did not finish booting; last init messages:"
  grep -a . "$ROOTFS/dev/kmsg" | tail -n 40 || true
fi

while [[ ! -f /run/blood-droid/.host_done ]] && kill -0 "$INIT_WRAP" 2>/dev/null; do
  sleep 1
done
kill "$INIT_WRAP" 2>/dev/null || true
wait "$INIT_WRAP" 2>/dev/null || true
' >/dev/null

  start_daemon --container-id "$CONTAINER_NAME"

  echo "[boot-android] waiting up to 120s for ${RUN_DIR}/.boot_completed"
  booted=0
  boot_deadline=$((SECONDS + 120))
  i=0
  while (( SECONDS < boot_deadline )); do
    if [[ -f "${RUN_DIR}/.boot_completed" ]]; then
      booted=1
      break
    fi
    i=$((i + 1))
    if (( i % 20 == 0 )) && ! docker ps --filter "name=^/${CONTAINER_NAME}$" --format '{{.ID}}' | grep -q .; then
      echo "error: container exited before boot_completed=1" >&2
      docker logs "$CONTAINER_NAME" >&2 || true
      exit 1
    fi
    sleep 0.1
  done

  if [[ "$booted" -ne 1 ]]; then
    echo "error: timed out waiting for sys.boot_completed=1 (120s)" >&2
    # Threads and their kernel wait channel, boot properties, init and logcat tails.
    DIAG="${OUT_DIR}/boot-timeout-diag.txt"
    {
    timeout -k 5 90 docker exec "$CONTAINER_NAME" sh -c '
      ps -eLo pid,tid,stat,wchan:32,comm
      init="$(cat /run/blood-droid/.init_pid 2>/dev/null || pgrep -x init | tail -n 1)"
      timeout -k 5 20 nsenter -t "$init" -p -m /system/bin/getprop | grep -E "bpf|boot|init\.svc|odsign|apexd"
      grep -av LibBpfLoader /rootfs/dev/kmsg | tail -n 80
      timeout -k 5 20 nsenter -t "$init" -p -m /system/bin/logcat -d -t 150' || true
    docker logs --tail 50 "$CONTAINER_NAME" || true
    } 2>&1 | tee "$DIAG" >&2 || true
    echo "[boot-android] boot timeout diagnostics: ${DIAG}${TEMP_NOTE}" >&2
    exit 1
  fi

  STATUS_OUT=""
  ready=0
  for i in $(seq 1 150); do
    STATUS_OUT="$("$BLOOD_DROID_BIN" status --run-dir "$RUN_DIR" 2>/dev/null || true)"
    if [[ "$STATUS_OUT" == *"bridge=true"* ]] && [[ "$STATUS_OUT" =~ clients=([1-9][0-9]*) ]]; then
      ready=1
      break
    fi
    sleep 0.1
  done
  T_READY="$(uptime_now)"
  echo "[boot-android] status: ${STATUS_OUT}"
  if [[ "$ready" -ne 1 ]]; then
    echo "error: expected clients>=1 and bridge=true in status: ${STATUS_OUT}" >&2
    cat "$DAEMON_LOG" >&2 || true
    exit 1
  fi
  docker logs "$CONTAINER_NAME" 2>/dev/null | grep '^\[container\]' || true
  T_INIT="$(cat "${RUN_DIR}/.t_init")"
  T_BOOT="$(cat "${RUN_DIR}/.t_boot")"
  echo "[boot-android] timing: docker run -> /init $(since "$T_RUN" "$T_INIT")s; /init -> boot_completed $(since "$T_INIT" "$T_BOOT")s; docker run -> boot_completed $(since "$T_RUN" "$T_BOOT")s; docker run -> boot_completed + bridge=true $(since "$T_RUN" "$T_READY")s"

  INIT_PID="$(cat "${RUN_DIR}/.init_pid")"
  android() { docker exec "$CONTAINER_NAME" nsenter -t "$INIT_PID" -p -m "$@"; }
  {
    echo "== boot_progress"; android /system/bin/logcat -b events -d | grep boot_progress || true
    echo "== ro.boottime"; android /system/bin/getprop | grep -E "ro\.boottime|sys\.boot" || true
    echo "== init (kmsg)"; docker exec "$CONTAINER_NAME" grep -aE "took|[Ww]ait|[Tt]imeout|processing action \(" /rootfs/dev/kmsg || true
    echo "== logcat"; android /system/bin/logcat -d -v monotonic | grep -aEi "timeout|took|waiting|SystemUI|hwcomposer|apexd|vold|binder" | head -n 400 || true
  } >"${OUT_DIR}/boot-profile.txt" 2>&1
  echo "[boot-android] boot profile: ${OUT_DIR}/boot-profile.txt${TEMP_NOTE}"

  if [[ -n "$APK_PATH" ]]; then
    APK_BASE="$(basename "$APK_PATH")"
    cp "$APK_PATH" "${RUN_DIR}/${APK_BASE}"
    chmod 0644 "${RUN_DIR}/${APK_BASE}"
    GUEST_APK="/run/blood-droid/${APK_BASE}"
    echo "[boot-android] installing APK: ${GUEST_APK}"
    T_INSTALL="$(date +%s%N)"
    if ! INSTALL_OUT="$("$BLOOD_DROID_BIN" install "$GUEST_APK" --run-dir "$RUN_DIR" 2>"${OUT_DIR}/install.err")"; then
      echo "error: install failed: ${INSTALL_OUT}" >&2
      cat "${OUT_DIR}/install.err" >&2 || true
      exit 1
    fi
    echo "[boot-android] install: ${INSTALL_OUT} ($((($(date +%s%N) - T_INSTALL) / 1000000)) ms)"
    PKG="${APP_PKG:-${INSTALL_OUT:-com.blooddroid.demo}}"
    echo "[boot-android] launching ${PKG}/${APP_ACT}"
    "$BLOOD_DROID_BIN" launch "$PKG" "$APP_ACT" --run-dir "$RUN_DIR"
    sleep 4
    echo "[boot-android] capturing ${OUT_DIR}/01_android13_before.png${TEMP_NOTE}"
    SHOT_OUT="$("$BLOOD_DROID_BIN" screenshot "${OUT_DIR}/01_android13_before.png" --run-dir "$RUN_DIR")" ||
      { echo "error: screenshot failed: ${SHOT_OUT}" >&2; cat "$DAEMON_LOG" >&2; exit 1; }
    echo "[boot-android] screenshot: ${SHOT_OUT}"
    status_now="$("$BLOOD_DROID_BIN" status --run-dir "$RUN_DIR")"
    echo "[boot-android] status: ${status_now}"
    if [[ "$SHOT_OUT" == *"source=wayland"* ]]; then
      echo "[boot-android] screenshot source: real SurfaceFlinger Wayland pixels"
    elif [[ "$status_now" =~ frames=[1-9] ]]; then
      echo "error: Wayland frames are committed but the screenshot did not use them" >&2
      exit 1
    else
      echo "[boot-android] WARN: no Wayland frames; screenshot source=android-screencap"
    fi
    echo "[boot-android] tapping (${TAP_X}, ${TAP_Y})"
    "$BLOOD_DROID_BIN" tap "$TAP_X" "$TAP_Y" --run-dir "$RUN_DIR"
    sleep 3
    echo "[boot-android] capturing ${OUT_DIR}/02_android13_after.png${TEMP_NOTE}"
    "$BLOOD_DROID_BIN" screenshot "${OUT_DIR}/02_android13_after.png" --run-dir "$RUN_DIR"
    echo "[boot-android] logcat (last 25 lines):"
    "$BLOOD_DROID_BIN" logcat 25 --run-dir "$RUN_DIR" || true
    echo "[boot-android] screenshot sizes:"
    stat -c '  %n: %s bytes' "${OUT_DIR}/01_android13_before.png" "${OUT_DIR}/02_android13_after.png" 2>/dev/null || true
    BEFORE_SIZE="$(stat -c '%s' "${OUT_DIR}/01_android13_before.png" 2>/dev/null || echo 0)"
    AFTER_SIZE="$(stat -c '%s' "${OUT_DIR}/02_android13_after.png" 2>/dev/null || echo 0)"
    if [[ "$BEFORE_SIZE" -le 2000 || "$AFTER_SIZE" -le 2000 ]]; then
      echo "error: screenshots must both be > 2000 bytes (before=${BEFORE_SIZE}, after=${AFTER_SIZE})" >&2
      exit 1
    fi
    if [[ "$NO_TAP_DIFF" -eq 0 ]] && cmp -s "${OUT_DIR}/01_android13_before.png" "${OUT_DIR}/02_android13_after.png"; then
      echo "error: before and after screenshots are identical" >&2
      exit 1
    fi
    echo "[boot-android] final status: $("$BLOOD_DROID_BIN" status --run-dir "$RUN_DIR" 2>/dev/null || true)"
  fi

  droid() { "$BLOOD_DROID_BIN" "$@" --run-dir "$RUN_DIR"; }
  fail() { echo "error: $*" >&2; exit 1; }
  cpu_usec() { awk '/^usage_usec/ {print $2}' "$1/cpu.stat"; }

  echo "[boot-android] === firewall: PolicySync enforced inside Android ==="
  for i in $(seq 1 90); do
    [[ "$(droid status)" == *"policy=applied"* ]] && break
    sleep 1
  done
  echo "[boot-android] status: $(droid status)"
  [[ "$(droid status)" == *"policy=applied"* ]] || fail "guest never applied the firewall policy"
  policy="$(droid firewall get)"
  location="$(android /system/bin/cmd location is-location-enabled --user 0 | tr -d '\r')"
  echo "[boot-android] policy: ${policy}; cmd location is-location-enabled: ${location}"
  [[ "$policy" != *"gps=false"* || "$location" == "false" ]] || fail "location enabled while gps is denied"
  if [[ -n "${PKG:-}" ]]; then
    for allow in deny allow deny; do
      droid firewall camera "$allow" >/dev/null
      # Allowing restores the default mode, which Android reports without a CAMERA entry.
      want="CAMERA: ignore"
      [[ "$allow" == "allow" ]] && want="(CAMERA: allow|Default mode: allow)"
      got=""
      for i in $(seq 1 60); do
        got="$(android /system/bin/cmd appops get "$PKG" CAMERA | tr -d '\r')"
        [[ "$got" =~ $want && "$(droid status)" == *"policy=applied"* ]] && break
        sleep 0.5
      done
      echo "[boot-android] firewall camera ${allow} -> cmd appops get ${PKG} CAMERA: ${got//$'\n'/ | }"
      [[ "$got" =~ $want ]] || fail "appops did not follow the firewall (${allow})"
    done
  fi

  echo "[boot-android] === firewall: global camera / mic / location toggles ==="
  # "<mic><camera>" (sensor 1, sensor 2): 1 = blocked, 2 = open. A sensor with no dumpsys entry was never toggled: open.
  sensor_states() {
    android /system/bin/dumpsys sensor_privacy |
      awk -F= '/sensor=/ { id = $2 + 0 } /state_type=/ { s[id] = $2 + 0 } END { printf "%d%d", (1 in s) ? s[1] : 2, (2 in s) ? s[2] : 2 }'
  }
  states="$(sensor_states)"
  [[ "$policy" != *"camera=false mic=false"* || "$states" == "11" ]] ||
    fail "mic/camera state after boot is ${states}, expected 11 (denied)"
  # Deny first: with nothing ever denied, the guest is deliberately left untouched.
  for allow in deny allow; do
    for cap in camera mic gps; do droid firewall "$cap" "$allow" >/dev/null; done
    # Microphone (sensor 1) and camera (sensor 2): state_type 1 = blocked, 2 = open.
    want_loc=false
    want_states=11
    if [[ "$allow" == "allow" ]]; then
      want_loc=true
      want_states=22
    fi
    got=""
    states=""
    for i in $(seq 1 100); do
      got="$(android /system/bin/cmd location is-location-enabled --user 0 | tr -d '\r')"
      states="$(sensor_states)"
      [[ "$got" == "$want_loc" && "$states" == "$want_states" && "$(droid status)" == *"policy=applied"* ]] && break
      sleep 0.2
    done
    echo "[boot-android] firewall camera/mic/gps ${allow}: location=${got} sensor state_type=${states}"
    [[ "$got" == "$want_loc" ]] || fail "location did not follow the firewall (${allow})"
    [[ "$states" == "$want_states" ]] || fail "camera/mic did not follow the firewall (${allow})"
  done

  # The toggles above end on "allow": put back the policy this boot was asked for.
  for cap in camera mic gps; do
    restore=allow
    [[ "$policy" != *"${cap}=false"* ]] || restore=deny
    droid firewall "$cap" "$restore" >/dev/null
  done
  want_loc=true
  [[ "$policy" != *"gps=false"* ]] || want_loc=false
  want_mic=2
  [[ "$policy" != *"mic=false"* ]] || want_mic=1
  want_cam=2
  [[ "$policy" != *"camera=false"* ]] || want_cam=1
  restored=0
  restore_deadline=$((SECONDS + 30))
  while (( SECONDS < restore_deadline )); do
    status_now="$(droid status)"
    got="$(android /system/bin/cmd location is-location-enabled --user 0 | tr -d '\r')"
    states="$(sensor_states)"
    if [[ "$status_now" == *"policy=applied"* && "$got" == "$want_loc" && "$states" == "${want_mic}${want_cam}" ]]; then
      restored=1
      break
    fi
    sleep 0.2
  done
  echo "[boot-android] firewall restored: $(droid firewall get); location=${got} sensor state_type=${states}; ${status_now}"
  [[ "$restored" -eq 1 ]] || fail "the initial firewall policy was not applied again after the self-tests"
  [[ "$(droid firewall get)" == "$policy" ]] || fail "firewall policy differs from the one before the self-tests"
  if [[ "$FIREWALL_MODE" == "strict" ]]; then
    [[ "$status_now" == *"firewall=strict"* ]] || fail "status is not firewall=strict: ${status_now}"
  fi

  echo "[boot-android] === freeze / thaw the live container ==="
  host_pid="$(docker inspect -f '{{.State.Pid}}' "$CONTAINER_NAME")"
  cgroup="/sys/fs/cgroup$(awk -F: '$1 == "0" {print $3}' "/proc/${host_pid}/cgroup")"
  u0="$(cpu_usec "$cgroup")"; sleep 3; u1="$(cpu_usec "$cgroup")"
  echo "[boot-android] running: container CPU $((u1 - u0)) us over 3s"
  droid freeze
  [[ "$(droid status)" == *"state=Frozen"* ]] || fail "status is not Frozen"
  [[ "$(docker inspect -f '{{.State.Paused}}' "$CONTAINER_NAME")" == "true" ]] || fail "container is not paused"
  u0="$(cpu_usec "$cgroup")"; sleep 3; u1="$(cpu_usec "$cgroup")"
  echo "[boot-android] frozen: container CPU $((u1 - u0)) us over 3s"
  [[ "$((u1 - u0))" -eq 0 ]] || fail "frozen container still used CPU"
  if droid tap "$TAP_X" "$TAP_Y"; then fail "tap accepted while frozen"; fi
  if droid force-stop "${PKG:-com.blooddroid.demo}"; then fail "force-stop accepted while frozen"; fi
  droid thaw
  [[ "$(droid status)" == *"state=Running"* ]] || fail "status is not Running after thaw"
  [[ "$(docker inspect -f '{{.State.Paused}}' "$CONTAINER_NAME")" == "false" ]] || fail "container still paused"
  android /system/bin/getprop sys.boot_completed

  if [[ -n "$DATA_DIR" ]]; then
    echo "[boot-android] previous boot marker: $(android /system/bin/cat /data/local/tmp/blood-droid-boot 2>/dev/null || echo none)"
    android /system/bin/sh -c "echo ${CONTAINER_NAME} > /data/local/tmp/blood-droid-boot; sync"
  fi
  if [[ -n "$SHARE_DIR" ]]; then
    probe=".blood-droid-share-probe.$$"
    echo "from-host-${CONTAINER_NAME}" > "${SHARE_DIR}/${probe}"
    seen="$(android /system/bin/cat "/mnt/shared/${probe}" || true)"
    rm -f "${SHARE_DIR}/${probe}"
    [[ "$seen" == "from-host-${CONTAINER_NAME}" ]] || fail "share-dir not visible in Android"
    echo "[boot-android] share-dir: Android read the host file at /mnt/shared"
  fi
  if [[ -n "$ADB_PORT" ]]; then
    # Android's netd drops the address Docker gave eth0, and routes replies nowhere.
    addr="$(docker inspect -f '{{range .NetworkSettings.Networks}}{{.IPAddress}}/{{.IPPrefixLen}}{{end}}' "$CONTAINER_NAME")"
    android /system/bin/ip addr replace "$addr" dev eth0
    android /system/bin/ip rule add pref 9000 from all lookup main
    android /system/bin/setprop ctl.restart adbd
    sleep 2
    echo "[boot-android] adb handshake on 127.0.0.1:${ADB_PORT}:"
    python3 -I - "$ADB_PORT" <<'ADBEOF' || fail "no adb reply on 127.0.0.1:${ADB_PORT}"
import socket, struct, sys
payload = b"host::\x00"
cmd = 0x4e584e43
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=5)
s.sendall(struct.pack("<6I", cmd, 0x01000001, 1 << 18, len(payload), sum(payload), cmd ^ 0xffffffff) + payload)
reply = s.recv(24)
print("[boot-android] adbd replied", reply[:4].decode("ascii", "replace"))
sys.exit(0 if reply[:4] in (b"AUTH", b"CNXN", b"STLS") else 1)
ADBEOF
  fi
  echo "[boot-android] apps: $(droid apps | head -n 5)"
  echo "[boot-android] notices: $(droid notices | head -n 5)"

  if [[ "$KEEP_RUNNING" -eq 0 ]]; then
    touch "${RUN_DIR}/.host_done"
    echo "[boot-android] shutting down host blood-droid cleanly"
    "$BLOOD_DROID_BIN" down --run-dir "$RUN_DIR"
    wait "$DAEMON_PID" || true
    DAEMON_PID=""
  fi
  echo "[boot-android] FULL MODE PASSED"
  exit 0
fi

start_daemon --demo
echo "[boot-android] launching container ${CONTAINER_NAME} with real /dev/binderfs"
docker run --rm \
  "${DOCKER_EXTRA[@]}" \
  --name "$CONTAINER_NAME" \
  --label blood-droid.managed=1 \
  --cap-add=SYS_CHROOT \
  --cap-add=SYS_ADMIN \
  --security-opt apparmor=unconfined \
  --device "${BINDER_DIR}/binder:/dev/binder" \
  --device "${BINDER_DIR}/hwbinder:/dev/hwbinder" \
  --device "${BINDER_DIR}/vndbinder:/dev/vndbinder" \
  -v "${BINDER_DIR}:/host-binderfs" \
  -v "${IMAGE}:/mnt/blood-droid.sqsh:ro" \
  -v "${RUN_DIR}:/run/blood-droid" \
  ubuntu:24.04 \
  bash -c '
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq >/dev/null
apt-get install -y -qq squashfs-tools python3 >/dev/null

ROOTFS=/rootfs
mkdir -p "$ROOTFS"
echo "[container] extracting stripped squashfs -> ${ROOTFS}"
unsquashfs -q -f -d "$ROOTFS" /mnt/blood-droid.sqsh

mkdir -p "$ROOTFS/proc" "$ROOTFS/dev" "$ROOTFS/sys" "$ROOTFS/run/blood-droid"
mount -t proc proc "$ROOTFS/proc" 2>/dev/null || mount --bind /proc "$ROOTFS/proc"
for dev in binder hwbinder vndbinder; do
  mount --bind "/host-binderfs/$dev" "/dev/$dev"
  : > "$ROOTFS/dev/$dev"
  mount --bind "/host-binderfs/$dev" "$ROOTFS/dev/$dev"
done
mount --bind /run/blood-droid "$ROOTFS/run/blood-droid"
mkdir -p "$ROOTFS/apex"
for apex_dir in "$ROOTFS/system/apex/"*; do
  if [[ -d "$apex_dir" ]]; then
    apex_name="$(basename "$apex_dir")"
    mkdir -p "$ROOTFS/apex/$apex_name"
    mount --bind "$apex_dir" "$ROOTFS/apex/$apex_name"
  fi
done

cleanup_mounts() {
  for apex_dir in "$ROOTFS/apex/"*; do
    umount "$apex_dir" 2>/dev/null || true
  done
  umount "$ROOTFS/run/blood-droid" 2>/dev/null || true
  for dev in binder hwbinder vndbinder; do
    umount "$ROOTFS/dev/$dev" 2>/dev/null || true
  done
  umount "$ROOTFS/proc" 2>/dev/null || true
}
trap cleanup_mounts EXIT

echo ""
echo "=== CHECK 1: Android 13 Build & Strip Verification ==="
chroot "$ROOTFS" /system/bin/sh -c "
  set -e
  echo \"build.prop version:\"
  grep -E \"^(ro.build.version.release|ro.hardware.hwcomposer|persist.waydroid.multi_windows)=\" /system/build.prop
  for banned in TrebuchetQuickStep; do
    if find /system -maxdepth 5 -name \"\${banned}.apk\" 2>/dev/null | grep -q .; then
      echo \"FAIL: found banned apk \${banned}.apk\"
      find /system -maxdepth 5 -name \"\${banned}.apk\" 2>/dev/null | head -n 5
      exit 1
    else
      echo \"absent: \${banned}.apk\"
    fi
  done
  ls -la /system/bin/linker64 /apex/com.android.runtime/lib64/bionic/libc.so /system/lib64/libc.so 2>&1 || true
"
echo "CHECK 1 PASS"

echo ""
echo "=== CHECK 2: Real Kernel Binder IPC Proof (BINDER_VERSION 0xc0046209) ==="
python3 - <<PYEOF
import fcntl, os, struct
BINDER_VERSION = 0xc0046209
for path in ["/dev/binder", "/dev/hwbinder", "/dev/vndbinder"]:
    fd = os.open(path, os.O_RDWR)
    try:
        buf = bytearray(4)
        fcntl.ioctl(fd, BINDER_VERSION, buf, True)
        ver = struct.unpack("<i", buf)[0]
        print(f"{path}: binder protocol v{ver}")
    finally:
        os.close(fd)
PYEOF
echo "CHECK 2 PASS"

echo ""
echo "=== CHECK 3: Real Android 13 servicemanager Live Boot on /dev/binder ==="
chroot "$ROOTFS" /system/bin/servicemanager >/tmp/servicemanager.log 2>&1 &
SM_PID=$!
sleep 1
if kill -0 "$SM_PID" 2>/dev/null; then
  echo "servicemanager LIVE pid=${SM_PID}"
  cat /tmp/servicemanager.log 2>/dev/null || true
  kill "$SM_PID" 2>/dev/null || true
  wait "$SM_PID" 2>/dev/null || true
  echo "servicemanager stopped cleanly"
else
  echo "servicemanager exited early:"
  cat /tmp/servicemanager.log 2>/dev/null || true
  exit 1
fi

if [[ -x "$ROOTFS/system/bin/hwservicemanager" ]]; then
  chroot "$ROOTFS" /system/bin/hwservicemanager >/tmp/hwservicemanager.log 2>&1 &
  HW_PID=$!
  sleep 1
  if kill -0 "$HW_PID" 2>/dev/null; then
    echo "hwservicemanager LIVE pid=${HW_PID}"
    kill "$HW_PID" 2>/dev/null || true
    wait "$HW_PID" 2>/dev/null || true
    echo "hwservicemanager stopped cleanly"
  else
    echo "hwservicemanager exited early:"
    cat /tmp/hwservicemanager.log 2>/dev/null || true
    exit 1
  fi
else
  echo "hwservicemanager: not present in image"
fi
echo "CHECK 3 PASS"

echo ""
echo "=== CHECK 4: Real Android 13 blood-droid-bridge Live Connection to Host blood-droid ==="
chroot "$ROOTFS" /system/bin/blood-droid-bridge \
  --socket /run/blood-droid/bridge.sock \
  --once \
  --test-mode \
  --send-notice com.lineageos.android13 "LineageOS 20.0 Live" "Android 13 Bionic + binderfs v8 connected to blood-droid"
echo "CHECK 4 PASS"
' &
# Waited on in the background so INT/TERM are handled at once.
RUN_PID=$!
wait "$RUN_PID"
RUN_PID=""

echo ""
echo "=== HOST DAEMON VERIFICATION ==="
STATUS_OUT="$("$BLOOD_DROID_BIN" status --run-dir "$RUN_DIR")"
echo "[boot-android] status: ${STATUS_OUT}"
if [[ "$STATUS_OUT" != *"state=Running"* ]]; then
  echo "error: expected host blood-droid status to contain state=Running" >&2
  cat "$DAEMON_LOG" >&2 || true
  exit 1
fi
if [[ "$KEEP_RUNNING" -eq 0 ]]; then
  echo "[boot-android] shutting down host blood-droid cleanly"
  "$BLOOD_DROID_BIN" down --run-dir "$RUN_DIR"
  wait "$DAEMON_PID" || true
  DAEMON_PID=""
fi
echo "[boot-android] host blood-droid log tail:"
tail -n 20 "$DAEMON_LOG" || true
echo "[boot-android] ALL CHECKS PASSED"
