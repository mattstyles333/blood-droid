# blood-droid

Standalone, zero-QEMU Blood `0.0.25` Android container runtime and headless APK test driver (Waydroid/LXC alternative).

## Layout

- `workspace.blood` — Blood `0.0.25` workspace pinning all 6 packages
- `Dockerfile` — SHA-256 pinned multi-stage build (`toolchain` → `check` → `build` → `prove`)
- `.github/workflows/` — GitHub Actions CI and release; the Docker stages run the same checks locally (`docker build --target prove .`)
- `tools/blood.sh` — wrapper pinning Blood `0.0.25` and `BLOOD_CC`
- `pkg/sys` (`droid_sys`) — C Linux syscall shim (`pkg/sys/c/sys_linux.c`, `bd_*`) + `service Sys` (`Sys.Live` + `Sys.Fake`)
- `pkg/wayland` (`droid_wayland`) — pure-Blood headless Wayland wire server/client (`wl_shm`, `SCM_RIGHTS`, `xdg_wm_base`, `wl_seat`) + PNG capture
- `pkg/runtime` (`droid_runtime`) — Android container supervisor (`cgroup v2` freeze/thaw, namespaces), bridge & permission firewall
- `pkg/driver` (`droid_driver`) — Unix control socket protocol (`ctrl.sock`) and ASCII-to-evdev / evdev-to-Android keymap
- `pkg/tear_host` (`droid_tear`) — Tear v4 model-checker host (`droid_tear.main`)
- `apps/blood-droid` (`droid_cli`) — unified CLI (`blood-droid`)
- `bridge/`, `scripts/`, `tests/` — Android C bridge daemon, AOSP image tooling, and interop tests

## Commands

```sh
./tools/blood.sh pkg lock && ./tools/blood.sh pkg fetch
./tools/blood.sh check . && ./tools/blood.sh lint .
./tools/blood.sh build droid_cli.main -o build/blood-droid
./tools/blood.sh build droid_tear.main -o build/blood-droid-tear
```

## Hard Rules

- Never run `sudo` or load host kernel modules automatically; `scripts/host-setup.sh --apply` is run by the host owner, by hand.
- All C code must compile cleanly with `-Wall -Wextra -Werror`.
- All Wayland `wl_shm` reads are bounds-checked (`offset + stride * height <= pool_size`, `dmabuf <= 64 MiB`).
- Firewall is unrestricted by default (matching Waydroid and stock Android). Opt in with `blood-droid up --firewall strict` (`camera`, `mic`, `gps`, `clipboard`, `contacts` denied) or `blood-droid firewall <perm> deny`; denied permissions are enforced inside Android.
- While container is `Frozen`, `Stopped`, or `Crashed`, no input or launch intents are delivered.
- Keep commits small, run `./tools/blood.sh check .` and `./tools/blood.sh lint .`, never pass `--no-verify`.
