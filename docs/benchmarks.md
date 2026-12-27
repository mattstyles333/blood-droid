# blood-droid benchmarks

Head-to-head of `blood-droid` and Waydroid + LXC on real Android 13 (LineageOS 20.0), in alternating paired trials, plus opt-in strict-firewall boots and `blood-droid` host micro-benchmarks, for `v2.0.0`. Every current number comes from one run of `scripts/bench_signal.py`. The runtime source measured is `main` `d1b1831`; the harness commits on top (`81e479a`) change only scripts and docs. Read [Caveats](#caveats) before quoting.

Baseline: lxc 1:5.0.3-2ubuntu7.3, python3-gbinder 1.3.1, waydroid 1.6.3, weston 13.0.0-4build3 in Docker, 3 paired trials.

## Summary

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

## Before and after

"Before" values are copied from the first committed version of this file (`add9cb6`, added after the `v1.0.0` tag). Its Android suite ran against `v1.0.0` (`070eb2c`) and its micro suite at `7a7655a`, same runtime source. The hosts were the same machine under different load, so treat small differences as noise.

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

Android anonymous RAM is higher than at `v1.0.0` (394.66 MiB then, 536.33 MiB now). The boot method, display size and kept `SystemUI` all changed; the cause was not isolated.

## Paired trials

In run order. Each cell is that trial's median.

| Trial | Runtime | Start (UTC) | Load 1/5/15 min | I/O PSI | Cold boot s | Start→boot s | Anon MiB | Freeze ms | Thaw ms | Shot ms | Tap ms | Install ms | Launch ms | Logcat ms |
|---:|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | blood-droid | 17:04:13Z | 105.85 / 118.55 / 110.69 | 1.14 | 43.26 | 39.25 | 536 | 131 | 107 | 67 | 290 | 1,263 | 228 | 88 |
| 1 | waydroid | 17:06:02Z | 92.09 / 110.96 / 108.9 | 2.08 | 44.64 | 34.63 | 547 | 500 | 474 | 347 | 557 | 4,071 | 891 | 92 |
| 2 | blood-droid | 17:07:55Z | 92.63 / 105.63 / 107.22 | 0.27 | 35.53 | 30.88 | 540 | 106 | 83 | 38 | 107 | 506 | 256 | 82 |
| 2 | waydroid | 17:09:19Z | 92.92 / 103.08 / 106.21 | 0.12 | 45.59 | 41.57 | 532 | 518 | 505 | 366 | 453 | 1,291 | 1,098 | 98 |
| 3 | blood-droid | 17:11:10Z | 99.83 / 102.78 / 105.75 | 3.45 | 34.60 | 30.19 | 531 | 80 | 80 | 36 | 157 | 662 | 232 | 23 |
| 3 | waydroid | 17:12:31Z | 80.52 / 97.35 / 103.69 | 0.21 | 25.02 | 21.76 | 536 | 409 | 383 | 282 | 388 | 516 | 825 | 62 |

## Default firewall (unrestricted)

`blood-droid up` ran without `--firewall`, so both runtimes are unrestricted. `blood-droid status` and `blood-droid apps` after the APK lifecycle (every screenshot had to report `source=wayland`):

- trial 1: `state=Running width=412 height=915 clients=1 frames=1 bridge=true firewall=unrestricted policy=applied`; `apps` listed `com.blooddroid.demo`
- trial 2: `state=Running width=412 height=915 clients=1 frames=1 bridge=true firewall=unrestricted policy=applied`; `apps` listed `com.blooddroid.demo`
- trial 3: `state=Running width=412 height=915 clients=1 frames=1 bridge=true firewall=unrestricted policy=applied`; `apps` listed `com.blooddroid.demo`

Guest probe (`cmd appops get com.blooddroid.demo CAMERA; cmd location is-location-enabled --user 0; dumpsys sensor_privacy`, sensor lines only) after the APK lifecycle. No sensor line means that toggle was never set:

- blood-droid, trial 1: `No operations.`; `Default mode: allow`; `true`
- waydroid, trial 1: `No operations.`; `Default mode: allow`
- blood-droid, trial 2: `No operations.`; `Default mode: allow`; `true`
- waydroid, trial 2: `No operations.`; `Default mode: allow`
- blood-droid, trial 3: `No operations.`; `Default mode: allow`; `true`
- waydroid, trial 3: `No operations.`; `Default mode: allow`

## Opt-in `--firewall strict`

Strict mode: 3/3 fresh boots passed every check (camera appop 3/3, microphone privacy 3/3, camera privacy 3/3, location off 3/3). Each boot is fresh: wait for `policy=applied`, install the APK, launch it, wait 5 s and `policy=applied` again, then probe once. A failed check is not retried.

| Boot | Pass | CAMERA ignore | Mic privacy | Camera privacy | Location off | APK install ms | Load 1 min |
|---:|---|---|---|---|---|---:|---:|
| 1 | yes | yes | yes | yes | yes | 1,288 | 60.76 |
| 2 | yes | yes | yes | yes | yes | 1,020 | 60.09 |
| 3 | yes | yes | yes | yes | yes | 1,058 | 51.03 |

- strict boot 1: `Uid mode: CAMERA: ignore`; `false`; `sensor=1`; `state_type=1`; `sensor=2`; `state_type=1`
- strict boot 2: `Uid mode: CAMERA: ignore`; `false`; `sensor=1`; `state_type=1`; `sensor=2`; `state_type=1`
- strict boot 3: `Uid mode: CAMERA: ignore`; `false`; `sensor=1`; `state_type=1`; `sensor=2`; `state_type=1`

- strict boot 1: `state=Running width=412 height=915 clients=1 frames=1 bridge=true firewall=strict policy=applied`
- strict boot 2: `state=Running width=412 height=915 clients=1 frames=1 bridge=true firewall=strict policy=applied`
- strict boot 3: `state=Running width=412 height=915 clients=1 frames=1 bridge=true firewall=strict policy=applied`

## Environment

| Property | Android head-to-head | Micro |
|---|---|---|
| Run (UTC) | 2026-12-27T17:02:55Z | 2026-12-27T16:58:50Z |
| Harness commit | `81e479a` | `81e479a` |
| OS | Ubuntu 24.04.5 LTS | Ubuntu 24.04.5 LTS |
| Kernel | 6.8.0-147-generic | 6.8.0-147-generic |
| CPU | AMD EPYC 7451 24-Core Processor | AMD EPYC 7451 24-Core Processor |
| Logical cores | 96 | 96 |
| RAM total MiB | 47114 | 47114 |
| RAM available MiB | 15544 | 13239 |
| CPU pinning | 6-11,54-59 | 0-5,48-53 |
| Load at start | 107.64, 123.11, 111.40 | 144.32, 123.55, 107.02 |
| Load at end | 49.03, 70.28, 90.57 | 107.64, 123.11, 111.40 |
| I/O PSI avg10 | 0.45 | 1.25 |
| Docker | 29.9.2 | 29.9.2 |
| Blood | 0.0.23 | 0.0.23 |

## Artifact hashes

| Suite | Artifact | Bytes | SHA-256 |
|---|---|---:|---|
| android | system.img | 1,827,717,120 | `30c87ee44412fee4f50173716a6bb7c6941d3021853f0adab4a249da8a9455ab` |
| android | vendor.img | 562,388,992 | `c49c75c0e703bac7f1495e6db0e9232390a6539b3d732999dd601c63cb01bdd3` |
| android | blood-droid | 1,071,400 | `94304951b7f1e89514c88e01deb5f7e39f731953de7ba57d2dea41892384aac7` |
| android | blood-droid-bridge-android-x86_64 | 60,800 | `034e2cb94511936fafc36f8bea868a4cb19b3898f38ec01e521a9f28ea4a6e7e` |
| android | BloodDroidDemo.apk | 12,691 | `9c40c7c561c1182ca91defedfbd8e9a89b6f340210eb839f79e2a3a38af13129` |
| micro | blood-droid | 1,071,400 | `94304951b7f1e89514c88e01deb5f7e39f731953de7ba57d2dea41892384aac7` |
| micro | blood-droid-tear | 428,744 | `cf2438d18632387db6f0456de46c6fdd7e6d761487c463fefbcfce193d2f6428` |
| micro | wayland_bench_client | 21,896 | `51e4a0ed66eb333328e44c988e35dc3972a96db1ae195a61aee59f0169ffbe3f` |

## blood-droid on Android 13

| Metric | n | Warmup | Median | p95 | Min | Max | Unit | Notes |
|---|---:|---:|---:|---:|---:|---:|---|---|
| cold_boot_total_s | 3 | 0 | 35.526 | 43.262 | 34.596 | 43.262 | s | docker run -> boot_completed=1, launcher focused, bridge and Wayland client connected |
| init_to_boot_completed_s | 3 | 0 | 30.880 | 39.250 | 30.190 | 39.250 | s | `exec /init` -> sys.boot_completed=1, polled every 100 ms via nsenter |
| launcher_focused_s | 3 | 0 | 33.190 | 41.257 | 31.612 | 41.257 | s | `exec /init` -> launcher focused |
| run_to_boot_completed_s | 3 | 0 | 33.211 | 41.248 | 33.165 | 41.248 | s | docker run -> sys.boot_completed=1 |
| container_anon_ram_mib | 3 | 0 | 536.328 | 539.918 | 531.219 | 539.918 | MiB | Docker container cgroup (Android + guest bridge + wrapper shell), 15 s after ready |
| container_working_set_mib | 3 | 0 | 1,281.305 | 1,465.129 | 1,179.551 | 1,465.129 | MiB | Docker container cgroup, memory.current - inactive_file |
| container_memory_current_mib | 3 | 0 | 2,375.367 | 3,388.801 | 1,833.574 | 3,388.801 | MiB | Docker container cgroup, includes page cache |
| host_daemon_rss_mib | 3 | 0 | 5.684 | 5.750 | 5.668 | 5.750 | MiB | VmRSS of `blood-droid up`, 15 s after ready |
| idle_cpu_pct | 3 | 0 | 2.934 | 5.159 | 1.873 | 5.159 | pct | container cgroup cpu.stat over 2 s, percent of one core |
| apk_install_ms | 3 | 0 | 661.920 | 1,263.143 | 506.496 | 1,263.143 | ms | `blood-droid install` CLI wall time |
| apk_launch_to_frame_ms | 3 | 0 | 231.897 | 255.594 | 228.289 | 255.594 | ms | `blood-droid launch` -> first changed screenshot (includes screenshot readback) |
| screenshot_ms | 15 | 0 | 47.399 | 73.325 | 33.024 | 73.325 | ms | `blood-droid screenshot`, source=wayland (SurfaceFlinger frame), PNG written |
| tap_to_pixel_ms | 3 | 0 | 156.516 | 290.098 | 107.303 | 290.098 | ms | `blood-droid tap` -> first changed screenshot (includes readback); logcat TAPS: 1 checked |
| logcat_ms | 15 | 0 | 60.818 | 240.644 | 17.864 | 240.644 | ms | `blood-droid logcat 20` via the guest bridge |
| host_daemon_rss_post_apk_mib | 3 | 0 | 7.797 | 7.852 | 7.789 | 7.852 | MiB | VmRSS of `blood-droid up` after install/launch/screenshots/tap/logcat |
| frozen_cpu_pct | 3 | 0 | 0.000 | 0.000 | 0.000 | 0.000 | pct | container cgroup over 2 s while `blood-droid freeze` |
| freeze_latency_ms | 30 | 1 | 106.379 | 188.626 | 55.646 | 244.979 | ms | `blood-droid freeze` CLI wall time (daemon -> /var/run/docker.sock), 1 warmup |
| thaw_latency_ms | 30 | 1 | 88.431 | 165.960 | 50.795 | 258.051 | ms | `blood-droid thaw` CLI wall time, 1 warmup |
| host_runtime_bytes | 1 | 0 | 1,071,400 | 1,071,400 | 1,071,400 | 1,071,400 | bytes | the blood-droid binary; excludes Docker and the helper image |
| helper_image_bytes | 1 | 0 | 92,425,319 | 92,425,319 | 92,425,319 | 92,425,319 | bytes | Docker image (ubuntu:24.04 + mount/strip tools) this boot path runs in |

### Warm restarts

| Metric | n | Warmup | Median | p95 | Min | Max | Unit | Notes |
|---|---:|---:|---:|---:|---:|---:|---|---|
| cold_boot_total_s | 2 | 0 | 18.441 | 19.292 | 17.591 | 19.292 | s | persisted /data volume; docker run -> boot_completed=1, launcher focused, bridge and Wayland client connected |
| init_to_boot_completed_s | 2 | 0 | 15.180 | 15.950 | 14.410 | 15.950 | s | persisted /data volume; `exec /init` -> sys.boot_completed=1, polled every 100 ms via nsenter |

### Strict mode

| Metric | n | Warmup | Median | p95 | Min | Max | Unit | Notes |
|---|---:|---:|---:|---:|---:|---:|---|---|
| apk_install_ms | 3 | 0 | 1,058.047 | 1,287.950 | 1,019.721 | 1,287.950 | ms | `blood-droid install` with --firewall strict, one fresh boot each |
| boots_passing_all_checks | 1 | 0 | 3 | 3 | 3 | 3 | count | of 3 boots: CAMERA ignore, mic and camera sensor privacy on, location off, applied |

## Waydroid + LXC on Android 13

| Metric | n | Warmup | Median | p95 | Min | Max | Unit | Notes |
|---|---:|---:|---:|---:|---:|---:|---|---|
| container_anon_ram_mib | 3 | 0 | 535.605 | 546.684 | 532.250 | 546.684 | MiB | LXC payload cgroup (Android only), 15 s after launcher |
| container_working_set_mib | 3 | 0 | 1,368.926 | 1,478.738 | 1,277.922 | 1,478.738 | MiB | LXC payload cgroup, memory.current - inactive_file |
| container_memory_current_mib | 3 | 0 | 3,004.621 | 3,349.117 | 2,127.344 | 3,349.117 | MiB | LXC payload cgroup, includes page cache |
| outer_anon_ram_mib | 3 | 0 | 585.941 | 597.203 | 572.066 | 597.203 | MiB | whole Docker container: Android + Waydroid/LXC/weston/dbus |
| outer_working_set_mib | 3 | 0 | 1,415.805 | 1,541.121 | 1,378.684 | 1,541.121 | MiB | whole Docker container |
| outer_memory_current_mib | 3 | 0 | 3,051.555 | 3,452.383 | 2,191.539 | 3,452.383 | MiB | whole Docker container |
| host_daemon_rss_mib | 3 | 0 | 83.688 | 84.258 | 67.359 | 84.258 | MiB | sum of VmRSS (shared pages counted per process): waydroid, lxc-start, weston, dbus, dnsmasq |
| idle_cpu_pct | 3 | 0 | 1.867 | 7.944 | 0.336 | 7.944 | pct | LXC payload cgroup cpu.stat over 2 s, percent of one core |
| outer_idle_cpu_pct | 3 | 0 | 4.516 | 6.649 | 3.751 | 6.649 | pct | whole Docker container over a second 2 s window |
| apk_install_ms | 3 | 0 | 1,290.727 | 4,070.760 | 516.359 | 4,070.760 | ms | `waydroid app install` CLI wall time |
| apk_launch_to_frame_ms | 3 | 0 | 891.047 | 1,097.588 | 825.225 | 1,097.588 | ms | `waydroid app launch` -> first changed screencap (includes screencap time) |
| screenshot_ms | 15 | 0 | 344.048 | 460.080 | 264.393 | 460.080 | ms | source=screencap (lxc-attach screencap -p) |
| tap_to_pixel_ms | 3 | 0 | 452.740 | 556.773 | 388.282 | 556.773 | ms | lxc-attach input tap on the button -> first changed screencap; logcat TAPS: 1 checked |
| logcat_ms | 15 | 0 | 86.019 | 126.638 | 59.392 | 126.638 | ms | source=lxc-attach logcat -d -t 20 |
| host_daemon_rss_post_apk_mib | 3 | 0 | 88.168 | 88.727 | 63.344 | 88.727 | MiB | same VmRSS sum after the APK lifecycle |
| frozen_cpu_pct | 3 | 0 | 0.000 | 0.000 | 0.000 | 0.000 | pct | payload cgroup over 2 s while `waydroid container freeze` |
| freeze_latency_ms | 30 | 1 | 494.920 | 616.377 | 336.851 | 792.064 | ms | `waydroid container freeze` CLI wall time (Python CLI -> D-Bus -> lxc-freeze), 1 warmup |
| thaw_latency_ms | 30 | 1 | 457.351 | 563.889 | 348.821 | 568.785 | ms | `waydroid container unfreeze` CLI wall time, 1 warmup |
| cold_boot_total_s | 3 | 0 | 44.639 | 45.593 | 25.016 | 45.593 | s | docker run -> boot_completed=1 AND launcher focused; includes dbus, weston, offline `waydroid init -f` + `upgrade -o` |
| init_to_boot_completed_s | 3 | 0 | 34.626 | 41.567 | 21.758 | 41.567 | s | `waydroid container start` -> sys.boot_completed=1, polled every 100 ms via lxc-attach |
| launcher_focused_s | 3 | 0 | 36.414 | 43.250 | 23.161 | 43.250 | s | `waydroid container start` -> launcher focused |
| run_to_boot_completed_s | 3 | 0 | 42.851 | 43.910 | 23.613 | 43.910 | s | docker run -> sys.boot_completed=1 |
| host_runtime_bytes | 1 | 0 | 658,081,792 | 658,081,792 | 658,081,792 | 658,081,792 | bytes | dpkg Installed-Size of 325 packages added over ubuntu:24.04 (lxc 1:5.0.3-2ubuntu7.3, python3-gbinder 1.3.1, waydroid 1.6.3, weston 13.0.0-4build3) |
| host_runtime_closure_bytes | 1 | 0 | 716,035,072 | 716,035,072 | 716,035,072 | 716,035,072 | bytes | same closure including packages ubuntu:24.04 already ships |

## Image strip check

| Metric | n | Warmup | Median | p95 | Min | Max | Unit | Notes |
|---|---:|---:|---:|---:|---:|---:|---|---|
| stripped squashfs zstd-9 size | 1 | 0 | 674,426,880 | 674,426,880 | 674,426,880 | 674,426,880 | bytes | strip-aosp.sh (18 paths removed) + bridge, rc and props |
| strip-aosp.sh wall time | 1 | 0 | 32,330.624 | 32,330.624 | 32,330.624 | 32,330.624 | ms | debugfs extract + strip + mksquashfs, as non-root in helper container |

## Micro-benchmarks (no Android)

| Metric | n | Warmup | Median | p95 | Min | Max | Unit | Notes |
|---|---:|---:|---:|---:|---:|---:|---|---|
| size blood-droid | 1 | 0 | 1,071,400 | 1,071,400 | 1,071,400 | 1,071,400 | bytes | file size on disk; blood-droid built --opt 3 --lto full as in the Dockerfile |
| size blood-droid-tear | 1 | 0 | 428,744 | 428,744 | 428,744 | 428,744 | bytes | file size on disk; blood-droid built --opt 3 --lto full as in the Dockerfile |
| direct ctrl.sock status | 200 | 20 | 0.220 | 0.414 | 0.123 | 1.106 | ms | connect+request+reply from Python, back to back |
| direct ctrl.sock tap | 200 | 20 | 0.166 | 0.432 | 0.125 | 1.089 | ms | connect+request+reply from Python, back to back; tap is the RPC ack only (no Wayland client or bridge attached) |
| direct ctrl.sock firewall | 200 | 20 | 0.183 | 0.411 | 0.122 | 1.141 | ms | connect+request+reply from Python, back to back |
| wl_shm frame latency 360x640 | 100 | 10 | 3.606 | 4.857 | 1.356 | 10.702 | ms | attach+damage+frame+commit+sync until both wl_callback.done; server copies and converts the wl_shm ARGB8888 buffer before replying; one reused gradient buffer |
| wl_shm frame rate 360x640 | 100 | 10 | 277.370 | 374.471 | 93.444 | 737.686 | fps | per-frame 1/latency (p95 is the fast end); aggregate over the run 269.908 fps; attach+damage+frame+commit+sync until both wl_callback.done; server copies and converts the wl_shm ARGB8888 buffer before replying; one reused gradient buffer |
| wl_shm pixel throughput 360x640 | 100 | 10 | 255.625 | 345.113 | 86.118 | 679.851 | MB/s | width*height*4 bytes / frame latency, 1 MB = 1e6 bytes (p95 is the fast end) |
| wl_shm frame latency 412x915 | 100 | 10 | 6.046 | 8.205 | 3.688 | 9.284 | ms | attach+damage+frame+commit+sync until both wl_callback.done; server copies and converts the wl_shm ARGB8888 buffer before replying; one reused gradient buffer |
| wl_shm frame rate 412x915 | 100 | 10 | 165.389 | 226.038 | 107.716 | 271.184 | fps | per-frame 1/latency (p95 is the fast end); aggregate over the run 160.387 fps; attach+damage+frame+commit+sync until both wl_callback.done; server copies and converts the wl_shm ARGB8888 buffer before replying; one reused gradient buffer |
| wl_shm pixel throughput 412x915 | 100 | 10 | 249.393 | 340.847 | 162.426 | 408.923 | MB/s | width*height*4 bytes / frame latency, 1 MB = 1e6 bytes (p95 is the fast end) |
| blood-droid screenshot PNG 412x915 | 20 | 2 | 50.001 | 64.686 | 40.684 | 65.250 | ms | CLI round trip incl. blank check, PNG encode and file write; source = Wayland wl_shm frame (gradient, 2562 byte PNG) |
| wl_shm frame latency 1080x1920 | 100 | 10 | 33.339 | 48.073 | 20.869 | 59.253 | ms | attach+damage+frame+commit+sync until both wl_callback.done; server copies and converts the wl_shm ARGB8888 buffer before replying; one reused gradient buffer |
| wl_shm frame rate 1080x1920 | 100 | 10 | 29.995 | 41.211 | 16.877 | 47.918 | fps | per-frame 1/latency (p95 is the fast end); aggregate over the run 29.091 fps; attach+damage+frame+commit+sync until both wl_callback.done; server copies and converts the wl_shm ARGB8888 buffer before replying; one reused gradient buffer |
| wl_shm pixel throughput 1080x1920 | 100 | 10 | 248.787 | 341.817 | 139.983 | 397.451 | MB/s | width*height*4 bytes / frame latency, 1 MB = 1e6 bytes (p95 is the fast end) |
| blood-droid screenshot PNG 1080x1920 | 20 | 2 | 143.341 | 173.682 | 106.081 | 191.044 | ms | CLI round trip incl. blank check, PNG encode and file write; source = Wayland wl_shm frame (gradient, 9131 byte PNG) |
| self-check wall time | 5 | 1 | 0.013 | 0.018 | 0.008 | 0.018 | s | --self-check: 200 trials x 48 model steps in-process (Sys.Fake); not the Tear model checker itself |
| self-check peak RSS | 5 | 1 | 1.500 | 1.500 | 1.500 | 1.500 | MiB | GNU time %M |

## Caveats

- Android runs nested in Docker with the scripts/boot-android.sh --full container script (loop-mounted stock images + OverlayFS, upper dirs on tmpfs), --network=none, not --privileged; /data on a Docker volume.
- Software rendering (ANGLE/SwiftShader): the host has no /dev/dri/renderD* device.
- Warm host page cache; shared host (see per-trial loadavg and io_psi_avg10).
- Alternating paired trials (blood-droid, Waydroid, ...); Waydroid + LXC + weston also nested in Docker (apparmor/seccomp unconfined, writable cgroups, loop devices).
- Both at 412x915 @ 180 dpi on CPUs 6-11,54-59.
- cold_boot_total_s for Waydroid includes dbus, weston and offline `waydroid init -f` + `upgrade -o`; for blood-droid it includes starting the daemon.
- launch and tap timings include screenshot readback: blood-droid reads its Wayland frame, Waydroid runs `screencap` inside Android.
- Shared, loaded host: processes are pinned to the listed CPUs but those CPUs are not reserved.
- Warm host page cache; dropping kernel caches requires root.
- Micro suite: no Android; the daemon is `up --demo` and Wayland frames come from a test client.
- Micro CPUs are on NUMA node 0, which has no local RAM on this host (memory access is remote).
- Micro latencies are timed by the Python harness, except Wayland frames, timed by the C client.
- No boot hung or was retried.

## Reproduction

From the repository root, with Docker, host `binderfs`, a JDK, the Android SDK/NDK, and LineageOS 20.0 `system.img` and `vendor.img` in `/tmp/bloodos-aosp/`:

```sh
python3 scripts/bench.py --signal     # or: python3 scripts/bench_signal.py
python3 scripts/bench.py --render --signal-json /tmp/blood-droid-bench/signal.json \
  --out-doc /tmp/blood-droid-bench/report.md
```

The run writes `signal.json`, `android.json`, `waydroid.json` and `micro.json` to `/tmp/blood-droid-bench/`. `bench.py --micro` and `--android` run one side alone.
