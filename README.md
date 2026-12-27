<h1><img src="docs/logo.svg" alt="blood-droid" height="120"></h1>

[![CI](https://github.com/mattstyles333/blood-droid/actions/workflows/ci.yml/badge.svg)](https://github.com/mattstyles333/blood-droid/actions/workflows/ci.yml)
[![Latest release](https://img.shields.io/github/v/release/mattstyles333/blood-droid)](https://github.com/mattstyles333/blood-droid/releases)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue)](LICENSE)
[![Blood 0.0.25](https://img.shields.io/badge/Blood-0.0.25-e63946)](https://github.com/anomalyco/blood)
![Android 13, zero QEMU](https://img.shields.io/badge/Android-13%20(Zero%20QEMU)-3ddc84)

**Run real Android 13 natively on Linux with ~6 MiB of host daemon RAM: zero QEMU, zero KVM, zero `--privileged`, one 1 MiB binary.** Written in [Blood `0.0.25`](https://github.com/anomalyco/blood) with a pure-Blood headless Wayland server, an opt-in guest-enforced permission firewall, a C (Bionic) guest bridge and Tear v4 state-model checking.

It is a headless runtime for installing, driving and screenshotting APKs, not a daily-driver desktop Android. The ~6 MiB is the host daemon alone: Android itself still needs its own memory (536 MiB anonymous RAM measured), and the Android boot runs in a Docker container.

## Why blood-droid?

Figures were measured on `v2.0.0` against Waydroid 1.6.3 + LXC on one host ([table and caveats](#benchmarks-blood-droid-vs-waydroid-lxc)); they have not been rerun for `v2.1.0`.

- **Tiny footprint:** `5.7 MiB` host daemon RSS (`7.8 MiB` after an APK lifecycle) and a `1.02 MiB` single binary, against Waydroid + LXC + Weston and friends at `83.7–88.2 MiB` RSS and `628 MiB` / 325 packages on disk. Both also need Docker in this setup.
- **Fast headless automation:** `47 ms` Wayland screenshots (7.3× faster than `screencap` under Waydroid), `106 / 88 ms` freeze/thaw (about 4.7–5.2× faster), `157 ms` tap-to-frame, `232 ms` launch-to-frame.
- **No `--privileged`, opt-in strict privacy:** a per-container `/dev/binderfs`. The boot container still gets added capabilities (including `SYS_ADMIN`) with seccomp and AppArmor unconfined. Permissions are unrestricted by default for compatibility; `--firewall strict` enforces camera, mic, GPS, clipboard and contacts denials inside Android (camera and mic toggles verified with `dumpsys sensor_privacy`).
- **Built for CI and APK testing:** commands report the guest's success or failure (`install`, `uninstall`, `clear-data`, `launch`, `tap`, `swipe`, `type`, `key`, `screenshot`, `ui-dump`, `shell`, `logcat --tag/--pid`, `wait-ready`, `status --json`), with a Wayland `xdg_wm_base.ping` keepalive, a separate composer watchdog and `@anomaly/tear@0.4.0` checks (12 invariants, 36 actions, the real `Supervisor`).

## See it

| Real Android 13 (LineageOS 20.0) | Headless `proof-suite` |
|:---:|:---:|
| ![Android 13 demo APK before and after a live tap](docs/screenshots/android13-apk-live.png) | ![Proof-suite frames before and after tap and type](docs/screenshots/proof-suite-sheet.png) |
| `examples/demo-apk` installed, launched, tapped and captured with `screencap` in a `boot-android.sh --full` container. | `demo-client` over the pure-Blood Wayland server, before and after synthetic tap and text. No Android image needed. |

## 30-second quickstart

The download and proof suite take about that; booting Android needs images and takes longer. Linux `x86_64`; no account or token needed.

```sh
TAG=v2.1.0
BASE=https://github.com/mattstyles333/blood-droid/releases/download/$TAG
curl -fsSLO "$BASE/blood-droid-$TAG-linux-x86_64.tar.gz"
curl -fsSLO "$BASE/SHA256SUMS"
sha256sum -c SHA256SUMS
mkdir blood-droid && tar -xzf "blood-droid-$TAG-linux-x86_64.tar.gz" -C blood-droid && cd blood-droid

./blood-droid check-host                          # binderfs, cgroup v2, userns, memfd
./blood-droid proof-suite /tmp/blood-droid-proof  # no Android image required
```

Boot real Android 13 (needs Docker and binder devices):

```sh
sudo ./scripts/host-setup.sh --apply    # once; loads binder and edits fstab, read it first
./scripts/fetch-aosp.sh                 # LineageOS 20.0 images into /tmp/blood-droid-aosp
./examples/demo-apk/build.sh /tmp/demo.apk   # needs JDK 17 and the Android SDK

./scripts/boot-android.sh --full --keep-running --bin ./blood-droid \
  --system /tmp/blood-droid-aosp/system.img \
  --vendor /tmp/blood-droid-aosp/vendor.img
# add --firewall strict to start with permissions denied
```

Then drive it, using the `--run-dir` from the teardown line the script prints:

```sh
export BLOOD_DROID_RUN_DIR=/path/printed/by/the/script
./blood-droid wait-ready --timeout 120
cp /tmp/demo.apk "$BLOOD_DROID_RUN_DIR/demo.apk"      # shared with the guest as /run/blood-droid
./blood-droid install /run/blood-droid/demo.apk
./blood-droid launch com.blooddroid.demo .MainActivity
./blood-droid tap 206 228
./blood-droid screenshot after.png
./blood-droid ui-dump window.xml
./blood-droid shell getprop ro.build.version.release
./blood-droid logcat 50 --tag ActivityManager
./blood-droid status --json
./blood-droid freeze && ./blood-droid thaw
./blood-droid uninstall com.blooddroid.demo
./blood-droid down                                    # then `docker rm -f` as printed
```

More in [docs/quickstart.md](docs/quickstart.md) and the [CLI reference](docs/cli-reference.md).

## How it works

```text
 HOST (Linux kernel)                          GUEST (Docker container, no --privileged)
 +------------------------------+             +-----------------------------------------+
 | blood-droid (one binary)     |             | Android 13  /init                       |
 |                              |             |                                         |
 |  Wayland server  wayland-0  <==frames======= SurfaceFlinger + hwcomposer.waydroid   |
 |                              ===input======>                                        |
 |  Bridge server   bridge.sock <==JSON lines=> blood-droid-bridge (C, Bionic)         |
 |                              |             |   - install / launch / input / logcat  |
 |  Control socket  ctrl.sock   |             |   - firewall enforcement               |
 |      ^      (masked in guest)|             |   - composer watchdog                  |
 |      |                       |             |                                         |
 |  Supervisor + firewall ------- freeze / thaw / health (Docker API) --> container    |
 +------^-----------------------+             |  private /dev/binderfs                  |
        |                                     +-----------------------------------------+
   blood-droid CLI
```

Details: [docs/architecture.md](docs/architecture.md).

## Benchmarks: blood-droid vs Waydroid (LXC)

All figures below were measured on `v2.0.0`. They have not been rerun for `v2.1.0`.

**Signal vs noise** (a difference counts only if the two runtimes' samples do not overlap; `n` is small and the host is loaded):

- Clearly lower for `blood-droid`: freeze, thaw, screenshot, tap → frame, launch → frame, host daemon RSS, host RSS after the APK lifecycle.
- Clearly lower for Waydroid: nothing.
- Overlapping, so no winner: APK install, `logcat`, cold boot, Android start → boot, Android anonymous RAM, Android working set, idle CPU.

| Metric (median) | blood-droid | Waydroid 1.6.3 + LXC | Notes |
|---|---:|---:|---|
| Cold boot, `docker run` → ready | 35.53 s | 44.64 s | ready = booted and launcher focused |
| Android start → `boot_completed=1` | 30.88 s | 34.63 s | `exec /init` vs `waydroid container start` |
| Warm restart, persisted `/data`: `docker run` → ready | 18.44 s | not measured | `n=2` |
| Android anonymous RAM / working set | 536 / 1,281 MiB | 536 / 1,369 MiB | +15 s after ready, Android cgroup |
| Host daemon RSS, before / after APK lifecycle | 5.7 / 7.8 MiB | 83.7 / 88.2 MiB | `blood-droid` vs waydroid + lxc-start + weston + dbus + dnsmasq |
| Host runtime on disk | 1.02 MiB (one binary) | 628 MiB (325 packages) | both also need Docker here; `blood-droid`'s boot uses a 92.4 MB helper image |
| Freeze / thaw | 106 / 88 ms | 495 / 457 ms | CLI wall time |
| CPU, idle / frozen (% of one core) | 2.9 / 0.0 % | 1.9 / 0.0 % | 2 s window per trial |
| Screenshot | 47 ms | 344 ms | `source=wayland` (SurfaceFlinger frame) vs `screencap` inside Android |
| Tap → first changed frame | 157 ms | 453 ms | `TAPS: 1` on every trial; includes screenshot readback |
| APK install | 662 ms | 1,291 ms | both unrestricted |
| Launch → first changed frame | 232 ms | 891 ms | includes screenshot readback |
| `logcat` tail 20 | 61 ms | 86 ms | returned 22 vs 22 lines |
| Default firewall in the guest, demo app | camera not restricted, location on, no sensor toggle (3/3) | camera not restricted, no sensor toggle (3/3); location not reported | after the APK lifecycle |
| Opt-in `--firewall strict`, fresh boots passing every check | 3/3 | not measured | `CAMERA ignore`, mic and camera sensor privacy on, location off; APK install 1,058 ms |

**Caveats**

- Both runtimes run nested in Docker on one busy shared host (1-minute load 81–106 at trial starts), in alternating paired trials (`n=3` each), with a warm page cache.
- Software rendering: the host has no `/dev/dri/renderD*`.
- Waydroid's cold boot includes starting dbus and weston and an offline `waydroid init` and `upgrade`; `blood-droid`'s includes starting its daemon.
- Both at `412x915 @ 180 dpi` on the same LineageOS 20.0 images, APK and CPUs `6-11,54-59`.
- Tap and launch timings include reading the screen back, which each runtime does differently. The demo button sits at a different height in each (status bar layout differs).
- No boot hung or was retried.
- Strict mode: 3/3 fresh boots passed every check (camera appop 3/3, microphone privacy 3/3, camera privacy 3/3, location off 3/3). That is a few boots, not a soak test.
- The micro figures (RPC, `wl_shm`, PNG) ran at a 1-minute load of 108–144; `v1.0.0` ran at about 19–41. PNG encode time in particular swings with load.

Per-trial figures, percentiles, hashes and reproduction: [docs/benchmarks.md](docs/benchmarks.md).

<details>
<summary>Blood optimization gains, <code>v1.0.0</code> → <code>v2.0.0</code></summary>

| Metric (median) | Before (`v1.0.0`, `070eb2c`) | `v2.0.0` | Read with |
|---|---:|---:|---|
| Direct `ctrl.sock` status RPC | 5.23 ms | 0.22 ms | 5 ms idle sleep removed |
| `wl_shm` frame, 360x640 | 7.29 ms | 3.61 ms |  |
| `wl_shm` frame, 412x915 | 10.15 ms | 6.05 ms |  |
| `wl_shm` frame, 1080x1920 | 25.96 ms | 33.34 ms | slower here, under much higher load (see Screenshot PNG row) |
| Screenshot PNG, 412x915 | not measured | 50.00 ms | load-sensitive |
| Screenshot PNG, 1080x1920 | 58.87 ms | 143.34 ms | load-sensitive; 1-minute load 108–144 now, about 19–41 then |
| Host RSS after APK lifecycle | 34.77 MiB | 7.80 MiB |  |
| Cold boot to ready | 48.92 s | 35.53 s | method changed too: unpacked stripped SquashFS → loop-mounted stock images; 360x640 → 412x915 |
| Freeze / thaw | 97.97 / 85.60 ms (`docker pause`) | 106 / 88 ms (`blood-droid freeze`) | not the same operation: before, `freeze` did not touch Android |
</details>

### Functional checks

- Headless `proof-suite`: `10/10` pass.
- `libwayland-client` interop (`tests/wayland_interop_client.c`): `LIBWAYLAND_INTEROP_PASS`.
- Tear v4 self-check: `200` trials, `0` violations across 12 invariant IDs, driving the real `Supervisor` over `Sys.Fake`; CI also checks that both planted bugs (`freeze_input_leak`, `perm_leak`) fail.
- `blood check .` and `blood lint .`: `0` findings.

## Feature Parity vs Waydroid

`blood-droid` is **not** at daily-driver parity with Waydroid. It is a headless Android test runtime.

### New and fixed in `v2.1.0`

- New commands: `uninstall`, `clear-data`, `shell`, `ui-dump`, `wait-ready`, `status --json`, `apps --refresh` and `logcat --tag/--pid`.
- A command the guest rejects or fails now returns an error; replies are matched to requests by `req_id` (`cmd_reply`).
- `status` reports committed frames (`frames=`), surfaces (`surfaces=`) and composer restarts (`restarts=`).
- While `Running`, the host pings Wayland clients (`xdg_wm_base.ping`) every 500 ms. The bridge separately restarts a deadlocked vendor composer (`BLOOD_DROID_WATCHDOG`), even when disconnected.
- `boot-android.sh --firewall strict --keep-running` leaves the strict policy in place after its self-tests.
- CI runs the Tear v4 self-check against the real `Supervisor`.

### What works on `main`

- Real Android 13 SurfaceFlinger frames through blood-droid's own Wayland server (`source=wayland`).
- Real container `freeze` / `thaw` / `down` / health polling over `/var/run/docker.sock` (`blood-droid up --container-id`, no `--demo`).
- Unrestricted by default; `--firewall strict` or `firewall <perm> deny` is enforced inside Android and re-applied on install and launch.
- `scripts/boot-android.sh --full`: boot from read-only loop-mounted images under OverlayFS, persistent `--data-dir`, shared `--share-dir`, `--adb-port`, and `--gpu auto|host|swiftshader`.
- APK install, uninstall, clear data, app list, launch, tap, text, named or evdev keys, shell, UI dump, screenshot and `logcat`, with a per-container `binderfs` and no `--privileged`.
- The `v2.1.0` release archive ships static Android `x86_64` and `arm64` bridges and `bridge/blood-droid-bridge.rc`, where `scripts/strip-aosp.sh` expects them.
- Tear v4 model checking of the runtime's invariants; `libwayland-client` interop.

### Still not at parity

| Area | Today |
|---|---|
| Native boot | Docker-free `blood-droid up` on Ubuntu 24.04 is blocked by `kernel.apparmor_restrict_unprivileged_userns=1` (needs privilege or an AppArmor profile). The working boot is `boot-android.sh` with Docker and loop mounts. |
| Input | Goes through the guest bridge's `cmd input`; the Wayland `/dev/input` FIFO path is untested. |
| Clipboard | Held in daemon/bridge memory only; no Android OS clipboard paste. |
| Desktop | No visible windows or multi-window integration. |
| Hardware | No tested GPU passthrough; no audio, camera, microphone, GPS or sensor passthrough. |
| Networking | No DHCP/DNS setup of its own. |
| Apps | No ARM translation; no Play Services / MicroG. |
| Images | Still relies on Waydroid's LineageOS OTA images and `hwcomposer.waydroid`. |

## Build from Source

```sh
./tools/blood.sh pkg fetch
./tools/blood.sh check . && ./tools/blood.sh lint .
./tools/blood.sh build --opt 3 --lto full droid_cli.main -o build/blood-droid   # as in the Dockerfile
./tools/blood.sh build droid_tear.main -o build/blood-droid-tear
./bridge/build.sh   # -Wall -Wextra -Werror into bridge/build/; static Android binaries need the NDK or `zig`
```

## Packages

| Directory | Package | Role |
|---|---|---|
| `pkg/sys` | `droid_sys` | Linux syscall C shim (`bd_*`) + `Sys.Live` / `Sys.Fake` |
| `pkg/wayland` | `droid_wayland` | Pure-Blood headless Wayland wire server/client & PNG capture |
| `pkg/runtime` | `droid_runtime` | Container supervisor, permission firewall & bridge protocol |
| `pkg/driver` | `droid_driver` | Control socket (`ctrl.sock`) protocol, ASCII-to-evdev & evdev-to-Android keymap |
| `pkg/tear_host` | `droid_tear` | Tear v4 invariant verification host (`blood-droid-tear`) |
| `apps/blood-droid` | `droid_cli` | Unified `blood-droid` CLI & daemon |

## Documentation

- [Benchmarks](docs/benchmarks.md) — measured percentiles, methodology, caveats, and reproduction.
- [Architecture](docs/architecture.md) — 6 Blood packages, Wayland server, Bionic C bridge, isolation, and `/init second_stage` boot.
- [Quickstart](docs/quickstart.md) — prerequisites, `check-host`, `proof-suite`, `demo-apk`, `strip-aosp.sh`, live Android 13 boot, and `validate-apk`.
- [CLI Reference](docs/cli-reference.md) — every command, flag, default, runtime file, environment variable, and exit code.
- [Tear Verification](docs/tear-verification.md) — `@anomaly/tear@0.4.0` integration, all 12 invariant IDs, deterministic replay, and planted-bug shrinking.

## License

[Apache-2.0](LICENSE). Android images and Waydroid's `hwcomposer` are downloaded separately and keep their own licenses.
