# Quickstart

This guide for `blood-droid` `v2.1.0` walks through host checks, the headless proof suite, building the demo APK, stripping a LineageOS 20.0 / Android 13 image, and booting real Android 13.

## Prerequisites

- **Host OS:** Linux `x86_64` with kernel `binderfs`, `squashfs`, and `cgroup v2`.
- **Toolchain (choose one):**
  - **Blood `0.0.30`** (`./tools/blood.sh`), `clang`, `lld`, `pkg-config`, `libwayland-dev`, `squashfs-tools`, `e2fsprogs`.
  - **Docker** (with BuildKit) to build and run the `Dockerfile` stages without installing Blood locally.
- **For `scripts/boot-android.sh --full` (section 5):** Docker, and binder devices under `/dev/binderfs`. If `bridge/build/` has no Android bridge (a source checkout), the script builds one, which needs the Android NDK (`ANDROID_NDK_HOME`) or `zig`. `--adb-port` also needs `python3`, and `--data-dir` needs `flock`.
- **Optional (for building `examples/demo-apk`):** JDK 17 (`javac`, `keytool`) and Android SDK (`aapt2`, `d8`, `zipalign`, `apksigner`, `android.jar`).

## Release Archive

[GitHub Releases](https://github.com/mattstyles333/blood-droid/releases) publishes `blood-droid-<tag>-linux-x86_64.tar.gz` and `SHA256SUMS`. No account or token is needed:

```sh
TAG=v2.1.0
BASE=https://github.com/mattstyles333/blood-droid/releases/download/$TAG
curl -fsSLO "$BASE/blood-droid-$TAG-linux-x86_64.tar.gz"
curl -fsSLO "$BASE/SHA256SUMS"
sha256sum -c SHA256SUMS
mkdir blood-droid && tar -xzf "blood-droid-$TAG-linux-x86_64.tar.gz" -C blood-droid
cd blood-droid
```

It holds `blood-droid`, `blood-droid-tear`, `blood-droid-bridge` (host build), `bridge/build/blood-droid-bridge-android-{x86_64,arm64}`, `bridge/blood-droid-bridge.rc` (also at the top level), `scripts/`, `examples/`, `docs/`, `README.md` and `LICENSE`. Inside it, run `./blood-droid` and pass `--bin ./blood-droid` to `boot-android.sh`.

## 1. Check Host Capabilities

```sh
blood-droid check-host
blood-droid check-host --json
```

Reports availability of `binderfs` (with `binder_protocol`), `cgroup_v2`, `userns`, and `memfd`.

## 2. Run the Headless Proof Suite (No Android Image Required)

```sh
blood-droid proof-suite /tmp/blood-droid-proof
```

This launches `blood-droid up --demo` and `blood-droid demo-client`, drives `status`, `screenshot`, `tap`, `type`, `key`, `firewall`, `clipboard`, `freeze`/`thaw`, and `down`, and writes:

- `/tmp/blood-droid-proof/01_initial.png`
- `/tmp/blood-droid-proof/02_after_input.png`

## 3. Build the Sample Android 13 APK

```sh
./examples/demo-apk/build.sh /tmp/demo.apk
```

The script auto-detects `ANDROID_HOME` / `ANDROID_SDK_ROOT` / `$HOME/.android-sdk` / `/opt/android-sdk` and JDK 17, compiles `MainActivity.java`, runs `d8`, `aapt2`, `zipalign`, and `apksigner`.

## 4. Fetch & Strip LineageOS 20.0 (Android 13)

Fetch an Android image or point `strip-aosp.sh` at an existing LineageOS 20.0 / Waydroid `system.img`:

```sh
blood-droid image fetch
./scripts/strip-aosp.sh \
  --system path/to/system.img \
  --output /tmp/lineage20-stripped.sqsh
```

`strip-aosp.sh` removes bloat APKs (`TrebuchetQuickStep`, `LineageSetupWizard`, `Dialer`, `LatinIME`, wallpapers, etc.; `SystemUI` is kept, because Android 13 boot stalls about 25 s without it), injects `bridge/blood-droid-bridge.rc` (and matching `blood-droid-bridge` binary if present or passed via `--bridge-bin`), appends headless Wayland/hwcomposer properties, and repacks with `mksquashfs -comp zstd -Xcompression-level 9`.

Use `--dry-run` to preview without writing files.

## 5. Boot Real Android 13 & Verify the Demo APK

Binder devices must exist first (`sudo ./scripts/host-setup.sh --apply`, once, run by the host owner).

The fastest boot uses the stock images, loop-mounted read-only under OverlayFS, with no strip or extract step:

```sh
./scripts/boot-android.sh --full \
  --system path/to/system.img \
  --vendor path/to/vendor.img \
  --apk /tmp/demo.apk \
  --data-dir /tmp/blood-droid-data \
  --out-dir /tmp/blood-droid-a13-out
```

`--image /tmp/lineage20-stripped.sqsh` boots the stripped image from step 4 instead of `--system`. `--data-dir` keeps Android's `/data` on the host, so the next boot with the same directory is a warm restart.

The firewall is unrestricted by default. Add `--firewall strict` to start with camera, microphone, location, clipboard and contacts denied inside Android.

The default display is `412x915`; default tap coordinates are half the width and a quarter of the height (`206, 228`). Override with `--tap-x` / `--tap-y`.

Artifacts written to `--out-dir`:
- `01_android13_before.png`
- `02_android13_after.png`
- `blood-droid.log`

Screenshots report `source=wayland` when they come from SurfaceFlinger's own Wayland frames, and `source=android-screencap` on the bridge fallback.

Pass `--keep-running` to leave the container and host daemon running after verification.

### Drive the running guest

Against a daemon left running with `--keep-running` (use the `--run-dir` it prints):

```sh
blood-droid wait-ready --run-dir "$RUN_DIR" --timeout 120
blood-droid status --json --run-dir "$RUN_DIR"
blood-droid shell --run-dir "$RUN_DIR" getprop ro.build.version.release
blood-droid ui-dump window.xml --run-dir "$RUN_DIR"
blood-droid clear-data com.blooddroid.demo --run-dir "$RUN_DIR"
blood-droid uninstall com.blooddroid.demo --run-dir "$RUN_DIR"
```

`wait-ready` needs `state=Running`, a connected bridge and `policy=applied`, so it never succeeds against a `--demo` daemon with no bridge. `shell` options go before the command.

## 6. Validate Any APK Against a Running Daemon

```sh
blood-droid validate-apk /run/blood-droid/app.apk \
  --run-dir /tmp/blood-droid-run \
  --out-dir /tmp/blood-droid-validate \
  --package com.example.app \
  --activity .MainActivity \
  --tap-x 180 \
  --tap-y 420
```

Runs `install`, `launch`, initial `screenshot`, `tap`, post-tap `screenshot`, and `logcat 20`, writing `01_initial.png` and `02_after_tap.png` to `--out-dir`.
