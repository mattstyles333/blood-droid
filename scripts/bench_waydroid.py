#!/usr/bin/env python3
"""Benchmark real Waydroid + LXC in an isolated Docker container (Android 13).

Uses the same LineageOS 20.0 system.img/vendor.img and BloodDroidDemo.apk as
bench_android.py and emits schema_version 1 JSON with suite "waydroid".
No sudo, no host packages: binderfs, network and cgroups are private to the
container. The host side starts the container; the trial itself runs inside it
(`--inner`), so no timed step pays `docker exec` overhead.
"""

import argparse
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # survives python3 -I
from bench_android import (BASE_DIR, CAPS, MIB, PACKAGE, REPO, Report, artifact, clock,  # noqa: E402
                           diff_pct, host_info, on_signal, parse_cpuset, png_parts, png_pixels,
                           run, sha256)

IMAGE = "blood-droid-bench-waydroid:local"
LXC_PATH = "/var/lib/waydroid/lxc"
LXC = ["-P", LXC_PATH, "-n", "waydroid"]
RUNTIME_ROOTS = ("waydroid lxc lxc-utils weston dbus dnsmasq-base iptables iproute2 "
                 "python3 python3-gbinder python3-gi").split()
# Waydroid picks SwiftShader GLES by default; these match bench_android.py.
PROPS = """ro.hardware.gralloc=default
ro.hardware.egl=angle
ro.hardware.vulkan=pastel
debug.renderengine.backend=skiagl
debug.sf.nobootanimation=1
service.sf.prime_shader_cache=0
ro.surface_flinger.use_color_management=false
ro.surface_flinger.has_HDR_display=false
persist.waydroid.multi_windows=false
"""
BUTTON_RGB = bytes((0x25, 0x63, 0xEB))


def log(msg):
    print(f"[bench-waydroid] {msg}", file=sys.stderr, flush=True)


# --- inside the container ---------------------------------------------------------

def spawn(cmd, logname):
    with open(f"/var/log/{logname}.log", "wb") as fh:
        return subprocess.Popen(cmd, stdout=fh, stderr=subprocess.STDOUT)


def wait_for(what, check, timeout=240, step=0.1):
    deadline = time.monotonic() + timeout
    while not check():
        if time.monotonic() > deadline:
            raise RuntimeError(f"timed out after {timeout}s waiting for {what}")
        time.sleep(step)


def attach(script, check=True, binary=False):
    proc = subprocess.run(["lxc-attach", *LXC, "--clear-env", "--", "/system/bin/sh", "-c", script],
                          capture_output=True, timeout=90)
    if check and proc.returncode != 0:
        raise RuntimeError(f"lxc-attach {script!r}: {proc.stderr.decode(errors='replace')[-500:]}")
    return proc.stdout if binary else proc.stdout.decode(errors="replace").strip()


def wall_ms(fn):
    start = time.monotonic()
    value = fn()
    return (time.monotonic() - start) * 1000, value


def lxc_state():
    return run(["lxc-info", *LXC, "-sH"], check=False).stdout.strip()


def prepare(width, height):
    cg = Path("/sys/fs/cgroup")
    # LXC places its payload beside PID 1's cgroup and strips an "init.scope"
    # leaf, so this name puts Android in /sys/fs/cgroup/lxc.payload.waydroid,
    # where the memory and cpu controllers are delegated.
    (cg / "init.scope").mkdir(exist_ok=True)
    for pid in (cg / "cgroup.procs").read_text().split():
        try:
            (cg / "init.scope/cgroup.procs").write_text(pid)
        except OSError:
            pass
    (cg / "init.scope/cgroup.procs").write_text(str(os.getpid()))
    for name in (cg / "cgroup.controllers").read_text().split():
        try:
            (cg / "cgroup.subtree_control").write_text(f"+{name}")
        except OSError as err:
            log(f"cgroup controller {name} not delegated: {err}")
    for i in range(256):  # loop nodes for Waydroid's image mounts
        if not os.path.exists(f"/dev/loop{i}"):
            os.mknod(f"/dev/loop{i}", 0o660 | 0o060000, os.makedev(7, i))
    for path in ("/run/dbus", "/run/user/0/pulse"):
        os.makedirs(path, exist_ok=True)
    os.chmod("/run/user/0", 0o700)
    # Waydroid bind-mounts a PulseAudio socket unconditionally; nothing listens.
    import socket
    socket.socket(socket.AF_UNIX).bind("/run/user/0/pulse/native")
    run(["dbus-daemon", "--system", "--fork"])
    os.environ.update(XDG_RUNTIME_DIR="/run/user/0", WAYLAND_DISPLAY="wayland-0")
    os.environ["DBUS_SESSION_BUS_ADDRESS"] = subprocess.run(
        ["dbus-daemon", "--session", "--fork", "--print-address=1"],
        stdout=subprocess.PIPE, text=True, check=True).stdout.strip()
    spawn(["weston", "--backend=headless-backend.so", "--shell=kiosk-shell.so", "--debug",
           f"--width={width}", f"--height={height}", "--socket=wayland-0", "--idle-time=0"], "weston")
    wait_for("weston socket", lambda: os.path.exists("/run/user/0/wayland-0"), 20, 0.02)
    run(["waydroid", "init", "-f"])
    cfg = Path("/var/lib/waydroid/waydroid.cfg")
    cfg.write_text(cfg.read_text().replace("[properties]\n", "[properties]\n" + PROPS))
    run(["waydroid", "upgrade", "-o"])


def boot(marks):
    marks["container_start"] = clock()
    spawn(["waydroid", "container", "start"], "container")
    wait_for("waydroid container daemon", lambda: "true" in run(
        ["dbus-send", "--system", "--print-reply", "--dest=org.freedesktop.DBus", "/",
         "org.freedesktop.DBus.NameHasOwner", "string:id.waydro.Container"]).stdout, 30, 0.02)
    session = spawn(["waydroid", "session", "start"], "session")

    def booted():
        if session.poll() is not None:
            raise RuntimeError(f"waydroid session exited with {session.returncode}")
        return attach("getprop sys.boot_completed", check=False) == "1"

    wait_for("sys.boot_completed=1", booted)
    marks["boot_completed"] = clock()
    wait_for("launcher focus", lambda: "launcher" in attach(
        "dumpsys window | grep mCurrentFocus", check=False).lower(), 120)
    marks["launcher"] = clock()


def cpu_window(cgroup):
    def usage():
        return int(re.search(r"usage_usec (\d+)", (cgroup / "cpu.stat").read_text()).group(1))
    a, t0 = usage(), time.monotonic()
    time.sleep(2)
    b, t1 = usage(), time.monotonic()
    return (b - a) / ((t1 - t0) * 1e6) * 100


def payload_cgroup():
    found = sorted(Path("/sys/fs/cgroup").glob("**/lxc.payload.waydroid"))
    if len(found) != 1:
        raise RuntimeError(f"LXC payload cgroup not found: {found}")
    return found[0]


def memory():
    out = {}
    for prefix, cg in (("container", payload_cgroup()), ("outer", Path("/sys/fs/cgroup"))):
        stat = dict(line.split() for line in (cg / "memory.stat").read_text().splitlines())
        current = int((cg / "memory.current").read_text())
        out[f"{prefix}_anon_ram_mib"] = int(stat["anon"]) / MIB
        out[f"{prefix}_working_set_mib"] = (current - int(stat["inactive_file"])) / MIB
        out[f"{prefix}_memory_current_mib"] = current / MIB
    daemons = {}
    for proc in Path("/proc").glob("[0-9]*"):
        try:
            args = (proc / "cmdline").read_bytes().replace(b"\0", b" ").decode(errors="replace")
            status = (proc / "status").read_text()
        except OSError:
            continue
        name = args.split(" ")[0].rsplit("/", 1)[-1]
        if name.startswith("python3") and "/usr/bin/waydroid " in args:
            name = "waydroid"
        elif name == "[lxc":  # lxc-start renames its monitor process
            name = "lxc-start"
        rss = re.search(r"^VmRSS:\s+(\d+) kB", status, re.M)
        if rss and (name == "waydroid" or name.startswith(("lxc-start", "weston", "dbus-daemon", "dnsmasq"))):
            daemons[name] = daemons.get(name, 0) + int(rss.group(1)) / 1024
    out["host_daemon_rss_mib"] = sum(daemons.values())
    return out, {k: round(v, 2) for k, v in sorted(daemons.items())}


def screencap():
    data = attach("screencap -p", binary=True)
    Path("/tmp/shot.png").write_bytes(data)
    return png_parts("/tmp/shot.png")[1]


def wait_changed(base, start, timeout=60):
    polls = 0
    while time.monotonic() - start < timeout:
        polls += 1
        if screencap() != base:
            return (time.monotonic() - start) * 1000, polls
    raise RuntimeError(f"screen did not change within {timeout}s")


def button_centre():
    width, height, bpp, pixels = png_pixels("/tmp/shot.png")
    hits = [i // bpp for i in range(0, len(pixels), bpp) if pixels[i:i + 3] == BUTTON_RGB]
    if not hits:
        raise RuntimeError("demo button colour not found in screenshot")
    xs, ys = [h % width for h in hits], [h // width for h in hits]
    return (min(xs) + max(xs)) // 2, (min(ys) + max(ys)) // 2


def weston_capture():
    for old in Path("/tmp").glob("wayland-screenshot*.png"):
        old.unlink()
    ms, proc = wall_ms(lambda: run(["weston-screenshooter"], check=False, cwd="/tmp", timeout=30))
    shots = list(Path("/tmp").glob("wayland-screenshot*.png"))
    if proc.returncode == 0 and shots:
        return ms, "x".join(map(str, png_parts(shots[0])[0][:2]))
    return None, (proc.stderr.strip().splitlines() or [f"exit {proc.returncode}"])[-1][:200]


def lifecycle(apk, out):
    values, facts = out["values"], out["facts"]
    ms, proc = wall_ms(lambda: run(["waydroid", "app", "install", apk], timeout=120))
    wait_for("package install", lambda: "package:" in attach(f"pm path {PACKAGE}", check=False), 60)
    values["apk_install_ms"] = [ms]

    base = screencap()
    start = time.monotonic()
    run(["waydroid", "app", "launch", PACKAGE], timeout=60)
    values["apk_launch_to_frame_ms"] = [wait_changed(base, start)[0]]
    time.sleep(5)

    values["screenshot_ms"] = [wall_ms(screencap)[0] for _ in range(5)]
    shutil.copy("/tmp/shot.png", "/tmp/idle.png")
    facts["png_size"] = "x".join(map(str, png_parts("/tmp/idle.png")[0][:2]))
    captures = [weston_capture() for _ in range(5)]
    facts["weston_capture"] = captures[0][1]
    if all(c[0] is not None for c in captures):
        values["weston_screenshot_ms"] = [c[0] for c in captures]

    screencap()
    tap = button_centre()
    facts["tap_xy"] = tap
    attach("logcat -c", check=False)
    base = png_parts("/tmp/idle.png")[1]
    start = time.monotonic()
    attach(f"input tap {tap[0]} {tap[1]}")
    values["tap_to_pixel_ms"] = [wait_changed(base, start)[0]]
    time.sleep(3)
    screencap()
    facts["tap_diff_pct"] = round(diff_pct("/tmp/idle.png", "/tmp/shot.png"), 3)
    counts = re.findall(r"BUTTON_TAPPED count=(\d+)", attach("logcat -d -s BloodDroidDemo:I"))
    facts["tap_count"] = max(map(int, counts), default=0)
    if facts["tap_count"] != 1:
        raise RuntimeError(f"expected TAPS: 1 after one tap, logcat says {facts['tap_count']}")

    samples = [wall_ms(lambda: attach("logcat -d -t 20")) for _ in range(5)]
    values["logcat_ms"] = [s[0] for s in samples]
    facts["logcat_lines"] = len(samples[-1][1].splitlines())


def freeze(out):
    cg = payload_cgroup()

    def toggle(verb, want):
        ms, _ = wall_ms(lambda: run(["waydroid", "container", verb], timeout=60))
        if lxc_state() != want:
            raise RuntimeError(f"`waydroid container {verb}` left the container {lxc_state()}")
        return ms

    time.sleep(3)
    active = cpu_window(cg)
    toggle("freeze", "FROZEN")
    time.sleep(0.2)
    out["values"]["frozen_cpu_pct"] = [cpu_window(cg)]
    toggle("unfreeze", "RUNNING")
    pairs = []
    for _ in range(11):
        pairs.append((toggle("freeze", "FROZEN"), toggle("unfreeze", "RUNNING")))
        time.sleep(0.3)
    out["values"]["freeze_latency_ms"] = [p[0] for p in pairs[1:]]
    out["values"]["thaw_latency_ms"] = [p[1] for p in pairs[1:]]
    out["facts"]["cpu_pct_before_freeze"] = round(active, 3)


def tail(path, lines=40):
    try:
        return "\n".join(Path(path).read_text(errors="replace").splitlines()[-lines:])
    except OSError as err:
        return f"unreadable: {err}"


def inner(args):
    signal.alarm(600)
    out = {"marks": {}, "values": {}, "facts": {}}
    try:
        prepare(args.width, args.height)
        out["marks"]["prepared"] = clock()
        boot(out["marks"])
        time.sleep(15)
        mem, out["facts"]["daemon_rss_mib"] = memory()
        out["values"].update({k: [v] for k, v in mem.items()})
        out["values"]["idle_cpu_pct"] = [cpu_window(payload_cgroup())]
        out["values"]["outer_idle_cpu_pct"] = [cpu_window(Path("/sys/fs/cgroup"))]
        out["facts"]["props"] = attach(
            "for p in ro.build.version.release ro.hardware.egl ro.hardware.vulkan "
            "ro.hardware.gralloc; do echo $p=$(getprop $p); done; wm size; wm density").splitlines()
        lifecycle(args.apk, out)
        if args.freeze:
            freeze(out)
    except Exception as err:  # reported verbatim by the host side
        out["error"] = f"{type(err).__name__}: {err}"
        out["logs"] = {n: tail(p) for n, p in (
            ("waydroid", "/var/lib/waydroid/waydroid.log"), ("session", "/var/log/session.log"),
            ("container", "/var/log/container.log"), ("weston", "/var/log/weston.log"))}
    finally:
        run(["waydroid", "session", "stop"], check=False, timeout=60)
        run(["waydroid", "container", "stop"], check=False, timeout=60)
    print(json.dumps(out))


# --- host side ------------------------------------------------------------------

def docker_flags(cpuset):
    return ["--init", "--network=none", f"--cpuset-cpus={cpuset}",
            "--security-opt", "apparmor=unconfined", "--security-opt", "seccomp=unconfined",
            "--security-opt", "writable-cgroups=true", "--security-opt", "systempaths=unconfined",
            *[f"--cap-add={c}" for c in CAPS
              if c not in ("MAC_ADMIN", "MAC_OVERRIDE", "PERFMON", "BPF", "CHECKPOINT_RESTORE", "SYS_RAWIO")],
            "--device-cgroup-rule=c 237:* rmw",  # private binderfs nodes
            "--device-cgroup-rule=b 7:* rmw", "--device", "/dev/loop-control"]


def trial(index, args, cpuset, system_img, vendor_img, apk, with_freeze):
    name = f"blood-droid-bench-waydroid-{os.getpid()}-{index}"
    images = "/etc/waydroid-extra/images"
    cmd = ["docker", "run", "-d", "--name", name, *docker_flags(cpuset),
           "-v", "/var/lib/waydroid",  # anonymous volume: overlayfs upperdir cannot sit on overlayfs
           "-v", f"{system_img}:{images}/system.img:ro", "-v", f"{vendor_img}:{images}/vendor.img:ro",
           "-v", f"{REPO / 'scripts'}:/bench:ro", "-v", f"{apk}:/apk/demo.apk:ro", IMAGE, "sleep", "900"]
    try:
        launched = clock()
        run(cmd)
        proc = run(["docker", "exec", name, "python3", "-I", "-B", "/bench/bench_waydroid.py", "--inner",
                    "--apk", "/apk/demo.apk", "--width", str(args.width), "--height", str(args.height),
                    *(["--freeze"] if with_freeze else [])], check=False, timeout=660)
        try:
            out = json.loads(proc.stdout.strip().splitlines()[-1])
        except (IndexError, ValueError):
            out = {"error": f"inner run exited {proc.returncode}: {proc.stderr[-3000:]}", "marks": {}}
        out["launched"] = launched
        return out
    finally:
        run(["docker", "rm", "-f", "-v", name], check=False)


def installed_bytes():
    query = ["dpkg-query", "-W", "-f",
             "${Package}\t${Installed-Size}\t${Pre-Depends},${Depends}\t${Provides}\n"]

    def packages(image):
        rows = run(["docker", "run", "--rm", "--network=none", image, *query]).stdout.splitlines()
        return {r.split("\t")[0]: r.split("\t")[1:] for r in rows}

    have, base = packages(IMAGE), packages("ubuntu:24.04")
    provides = {}
    for name, (_, _, virtual) in have.items():
        for item in virtual.split(","):
            if item.strip():
                provides.setdefault(item.split()[0], name)
    seen, todo = set(), list(RUNTIME_ROOTS)
    while todo:
        name = todo.pop()
        name = name if name in have else provides.get(name)
        if name is None or name in seen:
            continue
        seen.add(name)
        for group in have[name][1].split(","):
            options = [o.split()[0].split(":")[0] for o in group.split("|") if o.strip()]
            if options:
                todo.append(next((o for o in options if o in have or o in provides), options[0]))
    size = lambda names: sum(int(have[n][0] or 0) for n in names) * 1024
    versions = run(["docker", "run", "--rm", "--network=none", IMAGE, "dpkg-query", "-W",
                    "waydroid", "lxc", "weston", "python3-gbinder"]).stdout.split("\n")
    added = seen - set(base)
    return size(added), size(seen), len(added), [" ".join(v.split()) for v in versions if v]


NOTES = {
    "cold_boot_total_s": "docker run -> boot_completed=1 AND launcher focused; includes dbus, weston, "
                         "offline `waydroid init -f` + `upgrade -o`",
    "init_to_boot_completed_s": "`waydroid container start` -> sys.boot_completed=1, polled every 100 ms via lxc-attach",
    "container_anon_ram_mib": "LXC payload cgroup (Android only), 15 s after launcher",
    "container_working_set_mib": "LXC payload cgroup, memory.current - inactive_file",
    "container_memory_current_mib": "LXC payload cgroup, includes page cache",
    "outer_anon_ram_mib": "whole Docker container: Android + Waydroid/LXC/weston/dbus",
    "outer_working_set_mib": "whole Docker container",
    "outer_memory_current_mib": "whole Docker container",
    "host_daemon_rss_mib": "sum of VmRSS (shared pages counted per process): waydroid, lxc-start, weston, dbus, dnsmasq",
    "idle_cpu_pct": "LXC payload cgroup cpu.stat over 2 s, percent of one core",
    "outer_idle_cpu_pct": "whole Docker container over a second 2 s window",
    "frozen_cpu_pct": "payload cgroup over 2 s while `waydroid container freeze`",
    "freeze_latency_ms": "`waydroid container freeze` CLI wall time (Python CLI -> D-Bus -> lxc-freeze), 1 warmup",
    "thaw_latency_ms": "`waydroid container unfreeze` CLI wall time, 1 warmup",
    "apk_install_ms": "`waydroid app install` CLI wall time",
    "apk_launch_to_frame_ms": "`waydroid app launch` -> first changed screencap (includes screencap time)",
    "screenshot_ms": "source=screencap (lxc-attach screencap -p)",
    "weston_screenshot_ms": "source=weston (weston-screenshooter, compositor output)",
    "tap_to_pixel_ms": "lxc-attach input tap on the button -> first changed screencap; logcat TAPS: 1 checked",
    "logcat_ms": "source=lxc-attach logcat -d -t 20",
}
BOOT_KEYS = ("cold_boot_total_s", "init_to_boot_completed_s", "launcher_focused_s")


def write(path, result):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    partial = path.with_name(path.name + ".partial")
    partial.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    os.replace(partial, path)
    log(f"wrote {path}")


def stop(signum, frame):
    """Unwind into the cleanup once; later signals must not cut it short."""
    for other in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(other, signal.SIG_IGN)
    on_signal(signum, frame)


def host_main(args):
    Path(args.out).unlink(missing_ok=True)  # a failed run must not leave an old result
    node1 = Path("/sys/devices/system/node/node1/cpulist")
    cpuset = args.cpuset or (node1.read_text().strip() if node1.exists() else None)
    if not cpuset:
        sys.exit("error: no NUMA node 1 on this host; pass --cpuset")
    os.sched_setaffinity(0, parse_cpuset(cpuset))
    for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(signum, stop)
    system_img = Path(args.system_img).resolve(strict=True)
    vendor_img = Path(args.vendor_img).resolve(strict=True)
    BASE_DIR.mkdir(parents=True, exist_ok=True)

    timestamp = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    host = host_info(cpuset)
    git_sha = run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"]).stdout.strip()
    apk = BASE_DIR / "assets/BloodDroidDemo.apk"
    if not apk.exists():
        env = dict(os.environ)
        env.setdefault("JAVA_HOME", str(Path.home() / ".local/opt/jdk-17"))
        env.setdefault("ANDROID_HOME", str(Path.home() / ".android-sdk"))
        run([REPO / "examples/demo-apk/build.sh", apk], env=env)
    log("hashing input images")
    artifacts = [artifact("system.img", system_img), artifact("vendor.img", vendor_img),
                 artifact("BloodDroidDemo.apk", apk)]
    log("building image")
    with tempfile.TemporaryDirectory(prefix="waydroid-ctx-") as context:
        run(["docker", "build", "-q", "-t", IMAGE, "-f", REPO / "scripts/bench-waydroid.Dockerfile",
             context], timeout=1800)

    trials, failure = [], None
    for index in range(1, args.trials + 1):
        log(f"trial {index}/{args.trials}")
        out = trial(index, args, cpuset, system_img, vendor_img, apk, index == args.trials)
        if "error" in out:
            failure = out
            break
        trials.append(out)
        log(f"facts: {out['facts']}")

    for path, entry in ((system_img, artifacts[0]), (vendor_img, artifacts[1])):
        if sha256(path) != entry["sha256"]:
            raise RuntimeError(f"input image changed during the run: {path}")
    host["loadavg_end"] = list(os.getloadavg())
    flags = " ".join(docker_flags(cpuset))
    result = {"schema_version": 1, "suite": "waydroid", "timestamp_utc": timestamp, "git_sha": git_sha,
              "host": host, "artifacts": artifacts, "metrics": [], "baselines": [], "caveats": []}
    if failure:
        result.update(status="unavailable", reason=failure["error"], error_logs=failure.get("logs", {}),
                      docker_flags=flags)
        result["baselines"] = [{"name": "waydroid", "status": "unavailable", "reason": failure["error"]}]
        write(args.out, result)
        sys.exit(f"error: {failure['error']}")

    report = Report()
    for t in trials:
        marks = t["marks"]
        t["values"].update({
            "cold_boot_total_s": [max(marks["boot_completed"], marks["launcher"]) - t["launched"]],
            "init_to_boot_completed_s": [marks["boot_completed"] - marks["container_start"]],
            "launcher_focused_s": [marks["launcher"] - marks["container_start"]],
        })
    for key in dict.fromkeys(k for t in trials for k in t["values"]):
        unit = ("s" if key in BOOT_KEYS else "ms" if key.endswith("_ms")
                else "pct" if key.endswith("_pct") else "MiB")
        report.add("waydroid", key, unit, [x for t in trials for x in t["values"].get(key, [])],
                   warmup=1 if key in ("freeze_latency_ms", "thaw_latency_ms") else 0,
                   notes=NOTES.get(key, "`waydroid container start` -> launcher focused"))
    added, closure, count, versions = installed_bytes()
    report.add("waydroid", "host_runtime_bytes", "bytes", [added],
               notes=f"dpkg Installed-Size of {count} packages added over ubuntu:24.04 by the Depends closure "
                     f"of {' '.join(RUNTIME_ROOTS)} ({', '.join(versions)})")
    report.add("waydroid", "host_runtime_closure_bytes", "bytes", [closure],
               notes="same closure including packages ubuntu:24.04 already ships")
    report.add("waydroid", "image_size_mib", "MiB",
               [(artifacts[0]["bytes"] + artifacts[1]["bytes"]) / MIB], notes="stock ext4 system.img + vendor.img")
    facts = [t["facts"] for t in trials]
    result["metrics"] = report.metrics
    result["docker_flags"] = flags
    result["facts"] = facts
    result["baselines"] = [{"name": "waydroid", "status": "measured",
                            "reason": f"{versions} in Docker, {len(trials)} fresh-container boots"}]
    result["caveats"] = [
        "Waydroid + LXC nested in Docker, not a bare-metal install. Not --privileged; see docker_flags "
        "(apparmor/seccomp unconfined, writable cgroups, unmasked /proc and /sys, loop devices).",
        "iptables uses the nft backend and the DHCP CHECKSUM rule is skipped (no host modules loaded).",
        "PulseAudio socket is a dummy; container network is --network=none plus Waydroid's own bridge.",
        "Software rendering: ro.hardware.egl=angle, vulkan=pastel, gralloc=default, as in bench_android.py.",
        f"Display {args.width}x{args.height} (weston kiosk shell). bench_android.py defaults to 360x640, so "
        "screenshot, launch and tap timings are not like-for-like until both use one size.",
        f"Tap point is the button centre found in the screenshot: {facts[0]['tap_xy']}, not a fixed (180, 320).",
        "Warm host page cache; shared host (see loadavg and io_psi_avg10). Android /data is fresh per trial.",
        "Freeze CPU and latency samples come from the last trial only.",
        f"weston-screenshooter result: {facts[0]['weston_capture']}",
    ]
    write(args.out, result)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", default=str(BASE_DIR / "waydroid.json"))
    ap.add_argument("--trials", type=int, default=3)
    ap.add_argument("--width", type=int, default=412)
    ap.add_argument("--height", type=int, default=915)
    ap.add_argument("--system-img", default="/tmp/bloodos-aosp/system.img")
    ap.add_argument("--vendor-img", default="/tmp/bloodos-aosp/vendor.img")
    ap.add_argument("--cpuset", default=None)
    ap.add_argument("--inner", action="store_true", help=argparse.SUPPRESS)
    ap.add_argument("--apk", help=argparse.SUPPRESS)
    ap.add_argument("--freeze", action="store_true", help=argparse.SUPPRESS)
    args = ap.parse_args()
    if args.trials < 1:
        ap.error("--trials must be >= 1")
    inner(args) if args.inner else host_main(args)


if __name__ == "__main__":
    main()
