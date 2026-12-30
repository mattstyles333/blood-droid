# Architecture

`blood-droid` is structured as a 6-package Blood `0.0.28` workspace plus a small, dependency-free Bionic C guest daemon (`bridge/blood-droid-bridge.c`).

## Workspace Packages

Defined in [`workspace.blood`](../workspace.blood):

| Directory | Namespace / Package | Responsibility |
|---|---|---|
| `pkg/sys` | `droid_sys` | Low-level Linux syscall C shim (`bd_*`) and `Sys` algebraic effect with `Live` (real kernel) and `Fake` (deterministic in-memory) handlers. |
| `pkg/wayland` | `droid_wayland` | Pure-Blood headless Wayland wire server and client (`wayland-0`), SHM/dmabuf buffer tracking, touch/key broadcast, and PNG capture. |
| `pkg/runtime` | `droid_runtime` | Container `Supervisor` state machine (`Stopped`, `Starting`, `Running`, `Frozen`, `Crashed`), `FirewallPolicy` (unrestricted by default, strict deny opt-in), and `BridgeServer` JSON-line protocol. |
| `pkg/driver` | `droid_driver` | Control socket (`ctrl.sock`) RPC protocol (`ControlServer` / `ControlClient`) and `Keymap` (US ASCII to evdev plus Shift, evdev to Android keycodes). |
| `pkg/tear_host` | `droid_tear` | Tear v4 protocol host (`blood-droid-tear`) and `DroidModel` driving real `Supervisor`, `Firewall`, and `Capture` logic. |
| `apps/blood-droid` | `droid_cli` | Unified `blood-droid` CLI, daemon event loop, `proof-suite`, `demo-client`, and `validate-apk`. |

## Pure Core & `Sys` Effect Abstraction

All OS interactions (process liveness, `kill_pid`, `sleep_ms`, `now_ms`, `poll_any`, file unlink, bounded regular-file reads, shared-memory reads, Docker container control, and host capability probes) flow through the `droid_sys.Sys` effect:

- `droid_sys.Live` is provided by `apps/blood-droid/main.blood` for production execution on Linux.
- `droid_sys.Sys.Fake` is provided by `pkg/tear_host/model.blood` so Tear verification runs deterministically with zero side effects.
- `bd_unix_listen` connects to an existing socket path before unlinking it. If a live process answers, binding fails instead of taking the socket over.

## Headless Wayland Wire Server (`pkg/wayland`)

`blood-droid up` binds `${run_dir}/wayland-0` and speaks the Wayland wire protocol directly in Blood:

- Supports `ARGB8888`, `XRGB8888`, `ABGR8888` and `XBGR8888` pixel formats, `wl_shm` and `dmabuf` buffers.
- Reads a committed buffer in one C pass (`bd_shm_read_rgba`) that bounds-checks, copies and converts to RGBA.
- Reference-counts `wl_shm_pool` memory by pool serial, so a buffer stays readable after its pool object is destroyed and the pool's ID is reused. Android 13's `hwcomposer.waydroid` destroys the pool before the first commit; this is what delivers real SurfaceFlinger frames (`source=wayland`).
- `capture_primary_png` returns a `PrimaryCapture` and encodes the live frame without copying its pixels.
- Guards against 1x1 background surfaces: `screenshot` only uses a Wayland surface frame when `width > 1 && height > 1`, otherwise falling back to Android's `screencap` via `blood-droid-bridge`. The reply names the path used (`source=wayland` or `source=android-screencap`).
- Synchronizes clipboard permission state with the firewall (`wl.set_clipboard_allowed(sup.policy.clipboard)`).
- Receives at most 32 file descriptors per `SCM_RIGHTS` message. A truncated list (`MSG_CTRUNC`) closes every descriptor that arrived and fails the read.
- While the container is `Running`, sends `xdg_wm_base.ping` every 500 ms to each client that bound `xdg_wm_base`, so `hwcomposer.waydroid` threads do not stay blocked in `poll()`. No ping is sent while `Frozen`.
- `status` `frames=` counts committed frames and `surfaces=` counts live surfaces. A disconnected client's cached live frame is dropped.
- Broadcasts `Tap`, `Swipe`, `TypeText`, and `Key` events to connected Wayland clients and forwards them to the bridge when connected.

## Daemon Loop and Container Control

- **Event-driven:** when idle, `blood-droid up` blocks in `poll_any` on every Wayland, bridge and control socket (at most 50 ms) instead of sleeping and re-scanning.
- **`--container-id ID`:** `freeze`, `thaw`, `down` and liveness checks act on that Docker container through HTTP on `/var/run/docker.sock` (or a `unix://` `DOCKER_HOST`), with no `docker` subprocess. A `tcp://` or `ssh://` `DOCKER_HOST`, or a `DOCKER_CONTEXT` other than `default`, goes through the `docker` CLI instead. A context selected only with `docker context use` is not read.
- **Docker state reconciliation:** the health check reads the container's state (stopped or absent, running, paused), so a pause, unpause or death caused outside `blood-droid` is reflected as `Frozen`, `Running` or `Crashed`. An unreachable Docker daemon changes nothing.

## Guest Bridge Daemon (`bridge/blood-droid-bridge.c`)

`blood-droid-bridge` is a single-file C daemon (zero external dependencies beyond `libc`, no `system()` calls) injected into `/system/bin/blood-droid-bridge` with `bridge/blood-droid-bridge.rc`. `bridge/build.sh` builds static `x86_64` and `arm64` Android binaries (NDK clang when `ANDROID_NDK_HOME` is set, otherwise `zig cc` with static musl).

Key security and reliability properties:

- **No implicit shell:** the only shell is `/system/bin/sh -c`, run for an explicit `shell_exec` request. Other Android tools are executed directly; `am`, `pm` and `input` (shell wrappers on Android) are reached as `/system/bin/cmd activity`, `cmd package` and `cmd input`.
- **Strict input validation:** validates package names (`validate_package`), activities (`validate_activity`), URIs (`validate_uri`), APK paths (`validate_apk_path`: must be under `/data/local/tmp/` or `/run/blood-droid/`, end in `.apk`, no `..` or `//`), and capture paths (`validate_capture_path`: must be directly under `/run/blood-droid/` and end in `.png`).
- **Hardened screencap:** writes captures using `openat` with `O_EXCL | O_NOFOLLOW` semantics and verifies the 8-byte PNG magic signature on the host (`has_png_magic`) before writing the output file.
- **Confirmed execution:** requests carry a `req_id`. Commands answer with `cmd_reply` (`ok`, `output`, `error`); install, logcat and capture have their own replies. A rejected or failed command is an error on the host, and stale replies are dropped. `req_id = 0` requests get no `cmd_reply`.
- **Composer watchdog:** runs in the bridge's main loop and while reconnecting. `BLOOD_DROID_WATCHDOG` is `always` (default), `boot-only` (only until `sys.boot_completed=1`) or `off`; it is always off under `--once` and `--test-mode`. When at least 2 threads of the vendor composer sit in `poll` for 10 s, it restarts `vendor.hwcomposer-2-1`, at most 3 times. Each restart is reported as `composer_restart` (queued while disconnected) and shown as `restarts=` in `status`.
- **Monotonic timeouts:** and child operations use `CLOCK_MONOTONIC` deadlines (`INSTALL_TIMEOUT_MS = 30000`, `LOGCAT_TIMEOUT_MS = 5000`, `CAPTURE_TIMEOUT_MS = 4000`, `INPUT_TIMEOUT_MS = 3000`).
- **Bounded JSON escaping:** `logcat` keeps the newest 32 KiB (`MAX_LOGCAT_BYTES = 32768`) of 1 to 500 lines (default 50), optionally filtered by tag or PID, with UTF-8-aware JSON escaping. `shell` output is likewise tail-preserving at 32 KiB.

## Isolation & Security Boundaries

- **Control socket (`ctrl.sock`):** created with mode `0600` on the host and bind-masked over `/dev/null` inside the Android container (`mount --bind /dev/null "$ROOTFS/run/blood-droid/ctrl.sock"`) so guest processes cannot send control commands to the host daemon.
- **Per-container `binderfs`:** `scripts/boot-android.sh --full` mounts a fresh isolated `binderfs` at `$ROOTFS/dev/binderfs` and symlinks `binder`, `hwbinder`, and `vndbinder` without requiring `--privileged`.
- **Freeze/thaw:** `Supervisor.freeze()` and `Supervisor.thaw()` use `cgroup v2`, or `docker pause`/`unpause` with `--container-id`. While `Frozen`, `Stopped`, or `Crashed`, no input, `launch`, `force-stop`, `install`, `uninstall`, `clear-data`, `shell`, `ui-dump` or clipboard write reaches Android, and `screenshot` will not ask the bridge for a `screencap`.
- **Firewall:** unrestricted by default (`camera`, `mic`, `gps`, `clipboard`, `contacts`, `notifications` all allowed), and an unrestricted guest runs no extra `cmd` calls on install or launch. `up --firewall strict` starts with `camera`, `mic`, `gps`, `clipboard` and `contacts` denied (`notifications` allowed); `firewall <perm> deny` denies one at any time. Denials are enforced inside Android by the bridge. The global camera, microphone and location toggles count as applied only after `sys.boot_completed=1`.

## Linux Container PID-1 Boot (`scripts/boot-android.sh --full`)

In `--full` mode, `blood-droid` boots real LineageOS 20.0 / Android 13 without QEMU:

1. Host starts `blood-droid up --container-id <id>` with the chosen `--width`, `--height`, `--run-dir` and `--firewall`, creating `wayland-0`, `bridge.sock`, and `ctrl.sock`.
2. Container loop-mounts the system image (stripped SquashFS, or a stock ext4 `system.img` via `--system`) and `vendor.img` read-only under OverlayFS with a tmpfs upper layer; without loop devices it extracts them instead. It then injects the bridge and appends headless Wayland and software EGL/Vulkan properties.
3. Container prepares `/data` (a persistent host directory with `--data-dir`), `/metadata`, `/mnt`, `/storage`, `/tmp`, `/linkerconfig`, a clean `/dev`, an isolated `/dev/binderfs`, `/run/blood-droid` (with `ctrl.sock` masked to `/dev/null`), and `/apex/*`.
4. Runs `unshare --pid --fork --mount --uts` -> `mount -t proc` -> `pivot_root . old_root` -> `umount -l /old_root` -> `exec /init second_stage` as PID 1.
5. Polls `getprop sys.boot_completed` until `1`, then waits for host `blood-droid status` to report `bridge=true` and `clients>=1`.
