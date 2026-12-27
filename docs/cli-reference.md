# CLI Reference

Commands, flags, defaults, runtime files, environment variables and exit codes for [`apps/blood-droid/main.blood`](../apps/blood-droid/main.blood) and the scripts around it.

## Environment Variables

| Variable | Default | Description |
|---|---|---|
| `BLOOD_DROID_RUN_DIR` | `/tmp/blood-droid-run` | Default directory for daemon sockets (`wayland-0`, `bridge.sock`, `ctrl.sock`). Overridden by `--run-dir`. |
| `DOCKER_HOST`, `DOCKER_CONTEXT` | unset | Which daemon `--container-id` controls. Unset, empty or `unix://` uses `/var/run/docker.sock`; a `unix://PATH` uses that socket; `tcp://`, `ssh://` or a non-`default` context uses the `docker` CLI. |
| `BLOOD_DROID_WATCHDOG` | `always` | Read by `blood-droid-bridge` inside Android, not by the host CLI: `always`, `boot-only` or `off` (an unknown value means `always`). Set it with `setenv` in `bridge/blood-droid-bridge.rc`. |
| `BLOOD_DROID_BIN` | `/proc/self/exe` | Binary path spawned by `proof-suite` for daemon and client subprocesses. |

## Runtime Files (inside `run-dir`)

| File | Mode / Purpose |
|---|---|
| `wayland-0` | Pure-Blood headless Wayland Unix socket (`ABGR8888`/`XBGR8888`, `dmabuf`, input). |
| `bridge.sock` | Unix socket for `blood-droid-bridge` (Android guest daemon) newline-delimited JSON RPC. |
| `ctrl.sock` | Control RPC socket (`0600` on host, bind-masked to `/dev/null` inside Android container). |
| `capture-<req_id>.png` | Ephemeral screencap file written by `blood-droid-bridge` and unlinked by host after verification. |

## Exit Codes

- `0`: success (including `version`, `--version`, `-V`, no-arg and `--help` usage, `check-host`, and successful control RPCs).
- `1`: invalid arguments, unknown command, missing image/APK, RPC connection error, daemon/container rejection, or failed `validate-apk` step.

---

## Commands

### `version` | `--version` | `-V`

Prints `blood-droid 2.1.0` and exits `0`.

### `help` | `--help` | `-h`

Prints the command list and exits `0`. `--help` or `-h` after any command does the same without running it. For `type`, `clipboard` and `shell`, which take free text, only the first argument (after `--run-dir`, or `shell`'s `--timeout`) counts.

### `check-host [--json]`

Probes Linux host capabilities (`binderfs`, `cgroup_v2`, `userns`, `memfd`, and `binder_protocol`).

- `--json`: prints a single JSON object.

### `image <fetch|strip|info> [args...]`

- `image fetch [args...]`: runs `bash scripts/fetch-aosp.sh [args...]`.
- `image strip [args...]`: runs `bash scripts/strip-aosp.sh [args...]`.
- `image info <path>`: prints `path=<path> bytes=<size>` for an existing image file.

### `up [options]`

Starts the headless Wayland server, bridge server, and control server daemon loop. An unknown argument, or a value flag with no value or followed by a token starting with `-`, exits `1` before anything is created (so `up --run-dir -h` prints usage and starts nothing). At least one of `--demo`, `--image` or `--container-id`; `--demo` cannot be combined with the other two.

| Flag | Default | Description |
|---|---|---|
| `--run-dir DIR` | `$BLOOD_DROID_RUN_DIR` (`/tmp/blood-droid-run`) | Runtime socket directory. |
| `--width W` | `360` | Display width (`64..=4096`). |
| `--height H` | `640` | Display height (`64..=4096`). |
| `--demo` | off | Run in unprivileged demo mode without calling `Supervisor.start()`. |
| `--image PATH` | `""` | Rootfs image path passed to `DroidConfig.rootfs`. |
| `--cgroup PATH` | `""` | `cgroup v2` path passed to `DroidConfig.cgroup_path`. Requires `--image`. |
| `--container-id ID` | `""` | Docker container running Android. `freeze`, `thaw`, `down` and liveness act on it. |
| `--firewall unrestricted\|strict` (or `--firewall=MODE`) | `unrestricted` | Starting policy. `strict` denies `camera`, `mic`, `gps`, `clipboard` and `contacts`. |

### Control Commands

Control commands accept `--run-dir DIR` (for `shell`, before the command) and talk to `${run_dir}/ctrl.sock`. Numbers must parse strictly, and a value flag followed by a `-` token is an error. "Rejected unless `Running`" also applies while `Frozen`. A command the guest rejects or fails prints `error: ...` and exits `1`.

| Command | Description |
|---|---|
| `status [--json]` | Prints `state=<S> width=<W> height=<H> clients=<N> frames=<F> surfaces=<S> bridge=<bool> firewall=<unrestricted\|strict\|custom> policy=<status> restarts=<R>`. `frames` counts committed frames, `surfaces` live surfaces, `restarts` composer restarts reported by the bridge. `--json` prints an object with the same field names. |
| `wait-ready [--timeout SEC]` | Polls until `state=Running`, `bridge=true` and `policy=applied`, printing the status JSON. Default `60` s. Exits `1` on timeout, or at once if `Crashed` or `Stopped`. |
| `freeze` | Freezes container (`Running -> Frozen`). |
| `thaw` | Thaws container (`Frozen -> Running`). |
| `down` | Stops container and shuts down the daemon cleanly. |
| `install <apk>` | Installs an APK (`replace=true`). Needs `Running` and a connected bridge. |
| `uninstall <pkg>` | Uninstalls a package. Needs `Running` and a connected bridge. |
| `clear-data <pkg>` | Clears a package's data. Needs `Running` and a connected bridge. |
| `launch <pkg> [activity]` | Launches an intent. `activity` defaults to `""`. Needs `Running` and a connected bridge. |
| `force-stop <pkg>` | Force-stops a package. Needs `Running` and a connected bridge. |
| `shell [--timeout MS] <cmd...>` | Runs the joined arguments with `/system/bin/sh -c` in Android and prints the output (newest 32 KiB). `--timeout` defaults to `30000` and the host accepts up to `300000`, but the bridge limits a command to `100..30000` ms. `--` ends the options. A non-zero exit status is an error. |
| `ui-dump [out.xml]` | Runs `uiautomator dump` and prints the XML (up to 48 KiB), or writes it to `out.xml`. |
| `apps [--refresh]` | Lists third-party apps as `package<TAB>label<TAB>activity` lines from the last list the guest sent. `--refresh` asks the guest first (needs `Running` and a connected bridge). |
| `notices` | Lists recent notifications, newest first, as `package<TAB>title<TAB>body` (up to 64). |
| `screenshot <out.png>` | Writes the latest Wayland frame (`source=wayland`, when larger than 1x1), otherwise asks the bridge for `screencap` (`source=android-screencap`, needs `Running`). |
| `tap <x> <y>` | Touch down/up to Wayland clients and, if connected, the bridge. Rejected unless `Running`. |
| `swipe <x1> <y1> <x2> <y2> [steps]` | Touch down, motion, up. `steps` defaults to `6`, clamped to `1..=64`. Rejected unless `Running`. |
| `type <text>` | Types US-layout ASCII (the bridge accepts 1 to 256 bytes). Rejected unless `Running`. |
| `key <name\|code>` | `back`, `home`, `enter`, `del`, `esc`, `tab`, `space`, `up`, `down`, `left`, `right`, `power`, `volup`, `voldown`, `menu`, or a Linux evdev code (`1`-`767`). Rejected unless `Running`. |
| `firewall [get\|list]` | Prints the current policy. |
| `firewall <grant\|revoke> <perm>` | Allows or denies `camera`, `mic`, `gps`, `clipboard`, `contacts` or `notifications`. |
| `firewall <perm> <allow\|deny>` | Same as `grant` / `revoke`. |
| `clipboard [get]` | Prints the held clipboard. Refused while `clipboard` is denied. |
| `clipboard set <text>` | Sets the clipboard (up to 4096 bytes). Refused while `clipboard` is denied or unless `Running`. |
| `logcat [lines] [--tag TAG] [--pid PID]` | Newest log lines, default `50` (the bridge clamps to `1..500`, 32 KiB), filtered by tag and/or PID. Needs `Running` and a connected bridge. |

### `validate-apk <apk> [options]`

Runs `install` -> `launch` -> `screenshot` -> `tap` -> `screenshot` -> `logcat 20`.

| Flag | Default | Description |
|---|---|---|
| `--out-dir DIR` | `/tmp/blood-droid-validate` | Output directory for `01_initial.png` and `02_after_tap.png`. |
| `--run-dir DIR` | `$BLOOD_DROID_RUN_DIR` | Runtime socket directory. |
| `--package PKG` | install reply (fallback `com.blooddroid.demo`) | Package name to launch. |
| `--activity ACT` | `.MainActivity` | Activity to launch. |
| `--tap-x X` | `180` | Tap X coordinate. |
| `--tap-y Y` | `420` | Tap Y coordinate. |

### `demo-client [--run-dir DIR] [--width W] [--height H]`

Runs the headless Wayland test client used by `proof-suite`. Defaults: `width=360`, `height=640` (must be in `64..=4096`).

### `proof-suite <out_dir>`

Runs the full headless multi-process proof suite using `BLOOD_DROID_BIN` (or `/proc/self/exe`). Default `out_dir`: `/tmp/blood-droid-proof`.

---

## Scripts

### `scripts/boot-android.sh (--image <path.sqsh> | --system <system.img>) [options]`

Boots Android in a Docker container against a host `blood-droid up` daemon. Without `--full` it runs smaller binder, `servicemanager` and bridge checks. `--help` lists every option.

| Flag | Default | Description |
|---|---|---|
| `--image PATH` / `--system PATH` | | Stripped SquashFS rootfs, or a stock ext4 `system.img` (`--system` needs `--full`). One is required. |
| `--full` | off | Full Android 13 `/init` boot. Needs `--vendor`. |
| `--vendor PATH` | | `vendor.img`. |
| `--apk PATH` | | APK to install, launch, screenshot and tap (needs `--full`). |
| `--package PKG` | install reply, then `com.blooddroid.demo` | Package for `--apk`. |
| `--activity ACT` | `.MainActivity` | Activity for `--apk`. |
| `--width W` / `--height H` | `412` / `915` | Display size. The script accepts `16..8192`; `up` itself needs `64..4096`. |
| `--tap-x X` / `--tap-y Y` | `width/2` / `height/4` | Tap point, inside the display. |
| `--no-tap-diff` | off | Do not fail if the tap leaves the screen unchanged. |
| `--lcd-density DPI` | `180` | Android density, `1..2000`. |
| `--strip-whiteouts` | off | Hide launchers, setup wizard and dialer with OverlayFS whiteouts. |
| `--bridge-bin PATH` | `bridge/build/blood-droid-bridge-android-x86_64` | Bridge to inject; built with `bridge/build.sh` if missing. |
| `--data-dir DIR` | tmpfs | Persistent `/data` (needs `--full` and `flock`). Must be empty or an earlier blood-droid data directory (create `.blood-droid-data` in it to adopt it). Locked against a second boot. |
| `--share-dir DIR` | none | Host directory at `/mnt/shared` (needs `--full`). |
| `--adb-port PORT` | off | Publishes `adbd` on `127.0.0.1:PORT`, unauthenticated (needs `--full` and `python3`). |
| `--gpu auto\|swiftshader\|host` | `auto` | `auto` and `host` pass `/dev/dri` through (`host` requires a render node); rendering stays software. |
| `--cpuset LIST` | none | `docker --cpuset-cpus`. |
| `--firewall unrestricted\|strict` (or `--firewall=MODE`) | `unrestricted` | `strict` is passed to `blood-droid up`. |
| `--keep-running` | off | Leave the daemon (and with `--full` the container) running after checks pass, and print teardown commands. |
| `--bin PATH` | build from source | Prebuilt `blood-droid` binary. |
| `--out-dir DIR` | temporary | Logs and frames. A temporary one is removed on exit unless `--keep-running`. |
| `--binder-dir DIR` | `/dev/binderfs` | Host binderfs directory. |

In `--full` mode the self-tests toggle `camera`, `mic` and `gps`, then restore the policy the boot started with and require `policy=applied` (and `firewall=strict` for a strict boot), so `--firewall strict --keep-running` ends denied. If `sys.boot_completed=1` is not seen within 120 s, diagnostics go to `boot-timeout-diag.txt` in the output directory. Invalid values exit `2`.

### `scripts/strip-aosp.sh --system <path> --output <path> [options]`

| Flag | Default | Description |
|---|---|---|
| `--system PATH` | required | Input `system.img`. |
| `--output PATH` | required | Output image; may not be one of the inputs. |
| `--vendor PATH` | none | Input `vendor.img`. |
| `--format squashfs\|ext4` | `squashfs` | Output format. |
| `--bridge-rc PATH` | `bridge/blood-droid-bridge.rc` | Init script to inject. |
| `--bridge-bin PATH` | auto | Bridge binary for `/system/bin`. |
| `--lcd-density NUM` | `420` | `ro.sf.lcd_density` override. |
| `--workdir PATH` | `mktemp -d` | Working directory; a stale `rootfs` in it is removed. |
| `--keep-workdir` | off | Keep the working directory. |
| `--dry-run` | off | Validate inputs and print the plan. |
| `-h`, `--help` | | Help. |

### `scripts/fetch-aosp.sh [options]`

Downloads Waydroid's LineageOS 20.0 `system.img` and `vendor.img`, verifies SHA-256, resumes partial downloads and extracts to a temporary file before renaming. Needs `curl`, `unzip`, and `jq` or `python3`.

| Flag | Default | Description |
|---|---|---|
| `--arch x86_64\|arm64` | `x86_64` | Architecture. |
| `--out DIR` | `/tmp/blood-droid-aosp` | Output directory. |
| `--dry-run` | off | Print URLs, sizes and hashes only. |
| `-h`, `--help` | | Help. |

### `scripts/host-setup.sh`

| Flag | Description |
|---|---|
| `--check` | Read-only check of binder, binderfs and cgroup v2. |
| `--apply` | (root) Loads `binder_linux`, mounts `/dev/binderfs`, and persists the module, its `devices` option and the `/etc/fstab` mount. |
| `--install-waydroid` | Prints the binder setup and Waydroid + LXC install steps; changes nothing. |
| `--apply --install-waydroid` | (root, Ubuntu 24.04) Runs those steps. |

### `scripts/bench.py` and `scripts/bench_signal.py`

`bench.py --micro | --android | --all | --signal [--out-dir DIR]` runs benchmarks; `bench.py --render` turns their JSON into Markdown (`--micro-json`, `--android-json`, `--signal-json`, `--out-doc`, `--out-readme-section`). `--trials`, `--system-img` and `--vendor-img` apply to the Android runs, `--cpuset` to every suite.

`bench.py --signal` runs `bench_signal.py`, the alternating head-to-head against Waydroid, which also runs the micro suite (`--micro-cpuset`, default `0-5,48-53`). Its own flags are `--out`, `--trials`, `--system-img`, `--vendor-img`, `--cpuset` and `--micro-cpuset`. It needs `/dev/binderfs`.
