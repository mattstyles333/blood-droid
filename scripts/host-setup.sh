#!/usr/bin/env bash
# host-setup.sh — Explicit, idempotent owner-run setup for binder_linux &
# /dev/binderfs on an Ubuntu/Debian Linux host running blood-droid containers.
#
# Refuses to make any host changes unless --apply is explicitly passed.
# Use --check for a read-only diagnostic (safe without sudo).
#
# Usage:
#   host-setup.sh --check          Read-only check of binder/binderfs/cgroup v2
#   sudo host-setup.sh --apply     Load binder_linux, mount /dev/binderfs,
#                                  and persist the module, its devices option and
#                                  the binderfs mount (/etc/fstab) across reboots
#   host-setup.sh --install-waydroid
#                                  Print the bare-metal Waydroid + LXC install
#                                  steps (dry run, changes nothing)
#   sudo host-setup.sh --apply --install-waydroid
#                                  Binder setup, then run those steps (24.04 only)
#   host-setup.sh --help           Show this help and exit 0

set -euo pipefail

MODE=""
INSTALL_WAYDROID=0
WAYDROID_KEY="/usr/share/keyrings/waydroid.gpg"
WAYDROID_LIST="/etc/apt/sources.list.d/waydroid.list"
WAYDROID_DEB="deb [signed-by=${WAYDROID_KEY}] https://repo.waydro.id/ noble main"
BINDER_DEVICES="binder,hwbinder,vndbinder"
BINDERFS_DIR="/dev/binderfs"
MODULES_CONF="/etc/modules-load.d/blood-droid-binder.conf"
MODPROBE_CONF="/etc/modprobe.d/blood-droid-binder.conf"
MODPROBE_LINE="options binder_linux devices=${BINDER_DEVICES}"
FSTAB="/etc/fstab"
# /dev is rebuilt each boot; systemd creates the mount point and loads the module first.
FSTAB_LINE="binder ${BINDERFS_DIR} binder nofail,x-systemd.requires=systemd-modules-load.service 0 0"

usage() {
  sed -n '2,18p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

die() {
  printf '[host-setup] ERROR: %s\n' "$*" >&2
  exit 1
}

fstab_has_binderfs() {
  awk -v dir="${BINDERFS_DIR}" '$1 !~ /^#/ && $2 == dir { found = 1 } END { exit !found }' "${FSTAB}" 2>/dev/null
}

check_host() {
  local ok=1
  printf '=== blood-droid Host Capability Check (read-only) ===\n'

  if [[ -e /sys/fs/cgroup/cgroup.controllers ]]; then
    printf '[ok]   cgroup v2 mounted at /sys/fs/cgroup\n'
    if [[ -e /sys/fs/cgroup/cgroup.freeze ]]; then
      printf '[ok]   cgroup.freeze available (root or delegated subtree)\n'
    elif [[ -d /sys/fs/cgroup/user.slice ]]; then
      printf '[info] cgroup v2 active; cgroup.freeze appears on non-root child cgroups\n'
    else
      printf '[warn] cgroup.freeze not visible at /sys/fs/cgroup root\n'
    fi
  else
    printf '[miss] cgroup v2 not detected at /sys/fs/cgroup\n'
    ok=0
  fi

  if [[ -d /sys/module/binder_linux ]] || grep -q '^binder_linux ' /proc/modules 2>/dev/null; then
    printf '[ok]   kernel module binder_linux is loaded\n'
  else
    printf '[miss] kernel module binder_linux is NOT loaded\n'
    ok=0
  fi

  if mountpoint -q "${BINDERFS_DIR}" 2>/dev/null; then
    printf '[ok]   binderfs mounted at %s\n' "${BINDERFS_DIR}"
    local node
    for node in binder hwbinder vndbinder; do
      if [[ -e "${BINDERFS_DIR}/${node}" ]]; then
        printf '[ok]   %s/%s present\n' "${BINDERFS_DIR}" "${node}"
      else
        printf '[miss] %s/%s missing\n' "${BINDERFS_DIR}" "${node}"
        ok=0
      fi
    done
  elif [[ -e /dev/binder && -e /dev/hwbinder ]]; then
    printf '[ok]   legacy /dev/binder and /dev/hwbinder nodes present\n'
  else
    printf '[miss] %s not mounted (and no /dev/binder nodes)\n' "${BINDERFS_DIR}"
    ok=0
  fi

  if [[ -f "${MODULES_CONF}" ]]; then
    printf '[ok]   %s exists\n' "${MODULES_CONF}"
  else
    printf '[info] %s not present (optional persistence)\n' "${MODULES_CONF}"
  fi

  if grep -qxF "${MODPROBE_LINE}" "${MODPROBE_CONF}" 2>/dev/null; then
    printf '[ok]   %s sets the binder devices\n' "${MODPROBE_CONF}"
  else
    printf '[info] %s lacks "%s" (--apply writes it)\n' "${MODPROBE_CONF}" "${MODPROBE_LINE}"
  fi
  if fstab_has_binderfs; then
    printf '[ok]   %s mounts %s at boot\n' "${FSTAB}" "${BINDERFS_DIR}"
  else
    printf '[info] %s will not mount %s after a reboot; --apply adds: %s\n' "${FSTAB}" "${BINDERFS_DIR}" "${FSTAB_LINE}"
  fi

  if [[ "${ok}" -eq 1 ]]; then
    printf 'Result: READY for live Android containers.\n'
  else
    printf 'Result: Host needs setup for live Android containers.\n'
    printf 'Run when ready: sudo %s --apply\n' "$0"
  fi
}

apply_host() {
  if [[ "$(id -u)" -ne 0 ]]; then
    die "--apply requires root (run with: sudo $0 --apply)"
  fi

  printf '=== Applying blood-droid binder_linux host setup ===\n'

  if ! [[ -d /sys/module/binder_linux ]] && ! grep -q '^binder_linux ' /proc/modules 2>/dev/null; then
    printf '[step] modprobe binder_linux devices="%s"\n' "${BINDER_DEVICES}"
    modprobe binder_linux "devices=${BINDER_DEVICES}"
  else
    printf '[skip] binder_linux already loaded\n'
  fi

  if ! mountpoint -q "${BINDERFS_DIR}" 2>/dev/null; then
    printf '[step] mounting binderfs at %s\n' "${BINDERFS_DIR}"
    mkdir -p "${BINDERFS_DIR}"
    mount -t binder binder "${BINDERFS_DIR}"
  else
    printf '[skip] %s already mounted\n' "${BINDERFS_DIR}"
  fi

  if [[ ! -f "${MODULES_CONF}" ]]; then
    printf '[step] writing %s\n' "${MODULES_CONF}"
    cat > "${MODULES_CONF}" <<EOF
# Loaded for blood-droid Android containers
binder_linux
EOF
  else
    printf '[skip] %s already exists\n' "${MODULES_CONF}"
  fi

  if ! grep -qxF "${MODPROBE_LINE}" "${MODPROBE_CONF}" 2>/dev/null; then
    printf '[step] writing %s\n' "${MODPROBE_CONF}"
    printf '%s\n' "${MODPROBE_LINE}" > "${MODPROBE_CONF}"
  else
    printf '[skip] %s already set\n' "${MODPROBE_CONF}"
  fi

  if ! fstab_has_binderfs; then
    printf '[step] adding %s to %s\n' "${BINDERFS_DIR}" "${FSTAB}"
    [[ -z "$(tail -c 1 "${FSTAB}" 2>/dev/null)" ]] || printf '\n' >> "${FSTAB}"
    printf '%s\n' "${FSTAB_LINE}" >> "${FSTAB}"
  else
    printf '[skip] %s already lists %s\n' "${FSTAB}" "${BINDERFS_DIR}"
  fi

  printf '\n'
  check_host
}

print_waydroid_steps() {
  printf '=== Waydroid + LXC install (dry run, nothing changed) ===\n'
  printf '# binder setup (each step is skipped if already done)\n'
  printf 'modprobe binder_linux devices=%s\n' "${BINDER_DEVICES}"
  printf 'mkdir -p %s\n' "${BINDERFS_DIR}"
  printf 'mount -t binder binder %s\n' "${BINDERFS_DIR}"
  printf "printf '# Loaded for blood-droid Android containers\\\\nbinder_linux\\\\n' > %s\n" "${MODULES_CONF}"
  printf "echo '%s' > %s\n" "${MODPROBE_LINE}" "${MODPROBE_CONF}"
  printf "echo '%s' >> %s\n" "${FSTAB_LINE}" "${FSTAB}"
  printf '# Waydroid + LXC packages\n'
  printf 'apt-get update\n'
  printf 'apt-get install -y ca-certificates curl\n'
  printf 'curl -fsSL https://repo.waydro.id/waydroid.gpg -o %s\n' "${WAYDROID_KEY}"
  printf "echo '%s' > %s\n" "${WAYDROID_DEB}" "${WAYDROID_LIST}"
  printf 'apt-get update\n'
  printf 'apt-get install -y waydroid lxc weston\n'
  printf 'Run when ready: sudo %s --apply --install-waydroid\n' "$0"
}

require_noble() {
  grep -q '^VERSION_CODENAME=noble$' /etc/os-release \
    || die "--install-waydroid supports Ubuntu 24.04 (noble) only"
}

install_waydroid() {
  printf '=== Installing Waydroid + LXC ===\n'
  apt-get update
  apt-get install -y ca-certificates curl
  curl -fsSL https://repo.waydro.id/waydroid.gpg -o "${WAYDROID_KEY}"
  printf '%s\n' "${WAYDROID_DEB}" > "${WAYDROID_LIST}"
  apt-get update
  apt-get install -y waydroid lxc weston
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --check)
      MODE="check"; shift ;;
    --apply)
      MODE="apply"; shift ;;
    --install-waydroid)
      INSTALL_WAYDROID=1; shift ;;
    -h|--help)
      usage
      exit 0 ;;
    *)
      die "unknown option: $1 (try --help)" ;;
  esac
done

if [[ "${INSTALL_WAYDROID}" -eq 1 ]]; then
  case "${MODE}" in
    apply)
      [[ "$(id -u)" -eq 0 ]] || die "--apply requires root"
      require_noble
      apply_host
      install_waydroid ;;
    "")
      print_waydroid_steps ;;
    *)
      die "--install-waydroid cannot be combined with --check" ;;
  esac
  exit 0
fi

case "${MODE}" in
  check)
    check_host ;;
  apply)
    apply_host ;;
  "")
    printf 'Refusing to modify host without an explicit flag.\n\n'
    usage
    exit 1 ;;
esac
