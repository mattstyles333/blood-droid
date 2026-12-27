#!/usr/bin/env python3
"""Real Android 13 (LineageOS 20.0) container benchmarks for blood-droid.

Boots stock system.img + vendor.img (read-only loop mounts under OverlayFS) with
the container script of scripts/boot-android.sh --full and a live
`blood-droid up --container-id` daemon, at 412x915 @ 180 dpi. Emits the shared
`schema_version: 1` JSON with the same metric names as bench_waydroid.py. Never
uses sudo and never writes to the input images. The paired trials run the
default (unrestricted) firewall; `strict_probe` boots with `--firewall strict`
and records whether Android shows each denial. Needs docker, /dev/binderfs
(scripts/host-setup.sh), the Android SDK + NDK and a JDK.
"""

import argparse
import hashlib
import json
import math
import os
import re
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
# Beside this file: the Waydroid inner run mounts only scripts/.
HELPER_DOCKERFILE = Path(__file__).resolve().with_name("bench-android-helper.Dockerfile")
# Tagged by content, exactly as scripts/boot-android.sh names it.
HELPER_IMAGE = "blood-droid-bench-helper:" + hashlib.sha256(HELPER_DOCKERFILE.read_bytes()).hexdigest()[:12]
BASE_DIR = Path("/tmp/blood-droid-bench")
PACKAGE = "com.blooddroid.demo"
WIDTH, HEIGHT, DENSITY = 412, 915, 180
BUTTON_RGB = bytes((0x25, 0x63, 0xEB))
BOOT_TIMEOUT = 120
MIB = 1024 * 1024

CAPS = (
    "SYS_ADMIN SYS_CHROOT SYS_PTRACE SETUID SETGID CHOWN DAC_OVERRIDE DAC_READ_SEARCH FOWNER "
    "FSETID SYS_RESOURCE SYS_NICE NET_ADMIN NET_RAW KILL MKNOD AUDIT_WRITE AUDIT_CONTROL SETPCAP "
    "SYSLOG BLOCK_SUSPEND WAKE_ALARM SYS_BOOT IPC_LOCK IPC_OWNER NET_BIND_SERVICE NET_BROADCAST "
    "SYS_TIME MAC_ADMIN MAC_OVERRIDE PERFMON BPF CHECKPOINT_RESTORE SYS_RAWIO"
).split()

cleanup_containers = set()
cleanup_daemons = []
cleanup_volumes = set()


def log(msg):
    print(f"[bench-android] {msg}", file=sys.stderr, flush=True)


def clock():
    return time.clock_gettime(time.CLOCK_BOOTTIME)


def run(cmd, check=True, timeout=900, **kw):
    proc = subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          errors="replace", timeout=timeout, **kw)
    if check and proc.returncode != 0:
        raise RuntimeError(f"command failed ({proc.returncode}): {' '.join(map(str, cmd))[:300]}\n"
                           f"{proc.stdout[-2000:]}\n{proc.stderr[-2000:]}")
    return proc


def timed(cmd, **kw):
    start = time.monotonic()
    proc = run(cmd, **kw)
    return (time.monotonic() - start) * 1000.0, proc


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(4 * MIB), b""):
            digest.update(block)
    return digest.hexdigest()


def artifact(name, path):
    return {"name": name, "path": str(path), "bytes": os.path.getsize(path), "sha256": sha256(path)}


class Report:
    def __init__(self):
        self.metrics = []

    def add(self, group, name, unit, samples, warmup=0, notes=""):
        xs = sorted(samples)
        n = len(xs)
        self.metrics.append({
            "group": group, "name": name, "unit": unit, "n": n, "warmup": warmup,
            "median": round(statistics.median(xs), 3),
            "p95": round(xs[min(n - 1, math.ceil(0.95 * n) - 1)], 3),
            "min": round(xs[0], 3), "max": round(xs[-1], 3), "notes": notes,
        })
        log(f"{group} / {name}: median {self.metrics[-1]['median']} {unit} (n={n})")


# --- PNG helpers ------------------------------------------------------------

def png_parts(path):
    data = Path(path).read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise RuntimeError(f"not a PNG: {path}")
    pos, idat, header = 8, b"", None
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat += body
        pos += 12 + length
    return header, zlib.decompress(idat)


def png_pixels(path):
    (width, height, depth, colour, _, _, interlace), raw = png_parts(path)
    if depth != 8 or colour not in (2, 6) or interlace:
        raise RuntimeError(f"unsupported PNG format depth={depth} colour={colour}: {path}")
    bpp = 4 if colour == 6 else 3
    stride = width * bpp
    prev = bytearray(stride)
    out = bytearray()
    for y in range(height):
        start = y * (stride + 1)
        mode = raw[start]
        row = bytearray(raw[start + 1:start + 1 + stride])
        for i in range(stride):
            a = row[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if mode == 1:
                row[i] = (row[i] + a) & 255
            elif mode == 2:
                row[i] = (row[i] + b) & 255
            elif mode == 3:
                row[i] = (row[i] + (a + b) // 2) & 255
            elif mode == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                row[i] = (row[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out += row
        prev = row
    return width, height, bpp, bytes(out)


def diff_pct(a, b):
    wa, ha, bpa, pa = png_pixels(a)
    wb, hb, bpb, pb = png_pixels(b)
    if (wa, ha) != (wb, hb) or bpa != bpb:
        return 100.0
    changed = sum(1 for i in range(0, len(pa), bpa) if pa[i:i + bpa] != pb[i:i + bpa])
    return 100.0 * changed / (wa * ha)


def button_centre(path):
    width, _, bpp, pixels = png_pixels(path)
    hits = [i // bpp for i in range(0, len(pixels), bpp) if pixels[i:i + 3] == BUTTON_RGB]
    if not hits:
        raise RuntimeError("demo button colour not found in screenshot")
    xs, ys = [h % width for h in hits], [h // width for h in hits]
    return (min(xs) + max(xs)) // 2, (min(ys) + max(ys)) // 2


# --- host facts ---------------------------------------------------------------

def io_psi():
    found = re.search(r"some avg10=([0-9.]+)", Path("/proc/pressure/io").read_text())
    return float(found.group(1)) if found else 0.0


def host_info(cpuset):
    meminfo = dict(line.split(":", 1) for line in Path("/proc/meminfo").read_text().splitlines())
    osr = dict(line.split("=", 1) for line in Path("/etc/os-release").read_text().splitlines() if "=" in line)
    cpu = next(line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines()
               if line.startswith("model name"))
    blood = run([REPO / "tools/blood.sh", "--version"], check=False).stdout.strip()
    found = re.search(r"\d+\.\d+\.\d+", blood)
    return {
        "os": osr.get("PRETTY_NAME", "").strip('"'),
        "kernel": os.uname().release,
        "cpu_model": cpu,
        "cores_logical": os.cpu_count(),
        "ram_total_mib": int(meminfo["MemTotal"].split()[0]) // 1024,
        "ram_avail_mib": int(meminfo["MemAvailable"].split()[0]) // 1024,
        "cpuset_pin": cpuset,
        "loadavg_start": list(os.getloadavg()),
        "loadavg_end": [],
        "io_psi_avg10": io_psi(),
        "docker_version": run(["docker", "version", "--format", "{{.Server.Version}}"]).stdout.strip(),
        "blood_version": found.group(0) if found else blood,
    }


def parse_cpuset(text):
    cpus = set()
    for part in text.split(","):
        lo, _, hi = part.partition("-")
        cpus.update(range(int(lo), int(hi or lo) + 1))
    return cpus


# --- build ---------------------------------------------------------------------

def build_assets(assets):
    assets.mkdir(parents=True, exist_ok=True)
    binary = assets / "blood-droid"
    log("building blood-droid (--opt 3 --lto full)")
    run([REPO / "tools/blood.sh", "build", "--opt", "3", "--lto", "full", "droid_cli.main", "-o", binary],
        cwd=REPO, timeout=1800)
    log("building Android x86_64 bridge")
    bridge_dir = REPO / "bridge/build"
    had_build = bridge_dir.exists()
    bridge = assets / "blood-droid-bridge-android-x86_64"
    try:
        run([REPO / "bridge/build.sh", "--require-android"], cwd=REPO)
        shutil.copy2(bridge_dir / bridge.name, bridge)
    finally:
        if not had_build:
            shutil.rmtree(bridge_dir, ignore_errors=True)
    log("building BloodDroidDemo.apk")
    apk = assets / "BloodDroidDemo.apk"
    env = dict(os.environ)
    env.setdefault("JAVA_HOME", str(Path.home() / ".local/opt/jdk-17"))
    env.setdefault("ANDROID_HOME", str(Path.home() / ".android-sdk"))
    run([REPO / "examples/demo-apk/build.sh", apk], env=env)
    log("building helper image")
    with tempfile.TemporaryDirectory(prefix="bd-helper-ctx-") as context:
        run(["docker", "build", "-q", "-t", HELPER_IMAGE, "-f", HELPER_DOCKERFILE, context], timeout=1800)
    return binary, bridge, apk


def bench_image_strip(report, system_img, bridge, cpuset):
    """One stripped .sqsh: size and strip-aosp.sh wall time. Runs as this user."""
    name = f"blood-droid-bench-strip-{os.getpid()}"
    with tempfile.TemporaryDirectory(prefix="bd-strip-") as work:
        cleanup_containers.add(name)
        try:
            run(["docker", "run", "-d", "--name", name, f"--cpuset-cpus={cpuset}", "--network=none",
                 "--user", f"{os.getuid()}:{os.getgid()}", "-e", "TMPDIR=/work",
                 "-v", f"{system_img}:/in/system.img:ro", "-v", f"{REPO}/scripts:/repo/scripts:ro",
                 "-v", f"{REPO}/bridge/blood-droid-bridge.rc:/repo/bridge/blood-droid-bridge.rc:ro",
                 "-v", f"{bridge}:/in/bridge:ro", "-v", f"{work}:/work", HELPER_IMAGE, "sleep", "900"])
            ms, proc = timed(["docker", "exec", name, "/repo/scripts/strip-aosp.sh", "--system",
                              "/in/system.img", "--output", "/work/stripped.sqsh", "--bridge-bin", "/in/bridge"])
            found = re.search(r"Stripped (\d+) path", proc.stdout + proc.stderr)
            note = f"strip-aosp.sh ({found.group(1) if found else '?'} paths removed) + bridge, rc and props"
            report.add("image_strip", "stripped squashfs zstd-9 size", "bytes",
                       [os.path.getsize(Path(work) / "stripped.sqsh")], notes=note)
            report.add("image_strip", "strip-aosp.sh wall time", "ms", [ms],
                       notes="debugfs extract + strip + mksquashfs, as non-root in helper container")
        finally:
            run(["docker", "exec", name, "bash", "-c",
                 "chmod -R u+rwX /work 2>/dev/null; rm -rf /work/* /work/.[!.]*"], check=False)
            run(["docker", "rm", "-f", name], check=False)
            cleanup_containers.discard(name)


# --- Android session --------------------------------------------------------------

def container_script():
    """The script `boot-android.sh --full` runs inside its container, verbatim."""
    text = (REPO / "scripts/boot-android.sh").read_text()
    head = '"$HELPER_IMAGE" \\\n    bash -c \'\n'
    if text.count(head) != 1:
        raise RuntimeError("boot-android.sh container script not found")
    body = text.split(head)[1]
    return body[:body.index("\n' >/dev/null\n")]


class BootHang(RuntimeError):
    pass


class Android:
    def __init__(self, binary, bridge, system_img, vendor_img, work, tag, cpuset, data_volume=None,
                 up_args=()):
        self.binary, self.bridge, self.cpuset = binary, bridge, cpuset
        self.system_img, self.vendor_img = system_img, vendor_img
        self.name = f"blood-droid-bench-android-{os.getpid()}-{tag}"
        self.run_dir = Path(tempfile.mkdtemp(prefix=f"r-{tag}-", dir=work))
        self.run_dir.chmod(0o755)
        self.data_volume = data_volume
        self.up_args = list(up_args)
        self.daemon = None

    def cli(self, *args, check=True):
        return run([self.binary, *args, "--run-dir", self.run_dir], check=check, timeout=90)

    def cli_timed(self, *args):
        return timed([self.binary, *args, "--run-dir", self.run_dir], timeout=90)

    def guest(self, script, check=True):
        return run(["docker", "exec", self.name, "bash", "-c",
                    'exec nsenter -t "$(cat /run/blood-droid/.init_pid)" -p -m /system/bin/sh -c "$1"', "_", script],
                   check=check, timeout=90).stdout

    def alive(self):
        return run(["docker", "inspect", "-f", "{{.State.Running}}", self.name], check=False).stdout.strip() == "true"

    def boot(self):
        """docker run -> boot_completed, launcher focused and bridge + Wayland client connected."""
        # Android /data on a disk-backed volume, like Waydroid's; anonymous unless warm.
        data = f"{self.data_volume}:/android-data" if self.data_volume else "/android-data"
        cmd = ["docker", "run", "-d", "--name", self.name, f"--cpuset-cpus={self.cpuset}", "--network=none",
               "--security-opt", "apparmor=unconfined", "--security-opt", "seccomp=unconfined",
               *[f"--cap-add={c}" for c in CAPS], "--device-cgroup-rule=c 237:* rmw",
               "--device", "/dev/loop-control", "--device-cgroup-rule=b 7:* rmw",
               "--device", "/dev/binderfs/binder:/dev/host-binder", "-v", data,
               "-v", f"{self.system_img}:/mnt/system.src:ro", "-v", f"{self.vendor_img}:/mnt/vendor.img:ro",
               "-v", f"{self.bridge}:/mnt/bridge-bin:ro",
               "-v", f"{REPO}/bridge/blood-droid-bridge.rc:/mnt/bridge.rc:ro",
               "-v", f"{self.run_dir}:/run/blood-droid",
               "-e", "IMAGE_FS=ext4", "-e", f"LCD_DENSITY={DENSITY}", "-e", "STRIP_WHITEOUTS=0",
               "-e", f"DISPLAY_WIDTH={WIDTH}", "-e", f"DISPLAY_HEIGHT={HEIGHT}",
               HELPER_IMAGE, "bash", "-c", container_script()]
        cleanup_containers.add(self.name)
        launched = clock()
        run(cmd)
        with open(self.run_dir / "daemon.log", "wb") as logf:
            self.daemon = subprocess.Popen(
                [str(self.binary), "up", "--container-id", self.name, "--width", str(WIDTH), "--height",
                 str(HEIGHT), "--run-dir", str(self.run_dir), *self.up_args], stdout=logf, stderr=subprocess.STDOUT)
        cleanup_daemons.append(self.daemon)
        socks = [self.run_dir / n for n in ("wayland-0", "bridge.sock", "ctrl.sock")]
        deadline = time.monotonic() + 15
        while not all(s.is_socket() for s in socks):
            if self.daemon.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("blood-droid up did not create its sockets: "
                                   + (self.run_dir / "daemon.log").read_text(errors="replace")[-1000:])
            time.sleep(0.02)
        self.run_dir.chmod(0o755)
        for sock, mode in zip(socks, (0o666, 0o666, 0o600)):
            sock.chmod(mode)

        done = self.run_dir / ".boot_completed"
        deadline = time.monotonic() + BOOT_TIMEOUT + 15
        polls = 0
        while not done.exists():
            polls += 1
            if time.monotonic() > deadline or (polls % 20 == 0 and not self.alive()):
                logs = run(["docker", "logs", "--tail", "40", self.name], check=False).stdout
                raise BootHang(f"no boot_completed within {BOOT_TIMEOUT}s:\n{logs[-3000:]}")
            time.sleep(0.1)
        t_init = float((self.run_dir / ".t_init").read_text())
        t_boot = float((self.run_dir / ".t_boot").read_text())
        deadline = time.monotonic() + 120
        while "launcher" not in self.guest("dumpsys window | grep mCurrentFocus", check=False).lower():
            if time.monotonic() > deadline:
                raise BootHang("launcher never focused")
            time.sleep(0.1)
        launcher = clock()
        status = self.cli("status").stdout.strip()
        while "bridge=true" not in status or not re.search(r"clients=[1-9]", status):
            if time.monotonic() > deadline:
                raise RuntimeError(f"bridge/Wayland client not connected: {status}")
            time.sleep(0.1)
            status = self.cli("status").stdout.strip()
        ready = clock()
        return {"cold_boot_total_s": ready - launched, "init_to_boot_completed_s": t_boot - t_init,
                "launcher_focused_s": launcher - t_init, "run_to_boot_completed_s": t_boot - launched}

    def cgroup(self):
        pid = run(["docker", "inspect", "-f", "{{.State.Pid}}", self.name]).stdout.strip()
        line = next(l for l in Path(f"/proc/{pid}/cgroup").read_text().splitlines() if l.startswith("0::"))
        path = Path("/sys/fs/cgroup") / line[3:].lstrip("/")
        if self.name not in cleanup_containers or "docker" not in str(path):
            raise RuntimeError(f"unexpected container cgroup {path}")
        return path

    def rss_mib(self):
        status = Path(f"/proc/{self.daemon.pid}/status").read_text()
        return int(re.search(r"^VmRSS:\s+(\d+) kB", status, re.M).group(1)) / 1024

    def memory(self):
        cg = self.cgroup()
        stat = dict(l.split() for l in (cg / "memory.stat").read_text().splitlines())
        current = int((cg / "memory.current").read_text())
        return {"container_anon_ram_mib": int(stat["anon"]) / MIB,
                "container_working_set_mib": (current - int(stat["inactive_file"])) / MIB,
                "container_memory_current_mib": current / MIB,
                "host_daemon_rss_mib": self.rss_mib()}

    def cpu_pct(self):
        def usage():
            return int(re.search(r"usage_usec (\d+)", (cg / "cpu.stat").read_text()).group(1))
        cg = self.cgroup()
        a, t0 = usage(), time.monotonic()
        time.sleep(2)
        b, t1 = usage(), time.monotonic()
        return (b - a) / ((t1 - t0) * 1e6) * 100

    def close(self):
        if self.daemon and self.daemon.poll() is None:
            if self.alive():
                self.guest("sync", check=False)
            self.cli("thaw", check=False)
        run(["docker", "rm", "-f", "-v", self.name], check=False)
        cleanup_containers.discard(self.name)
        if self.daemon and self.daemon.poll() is None:
            self.cli("down", check=False)
            try:
                self.daemon.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.daemon.kill()
                self.daemon.wait()
        shutil.rmtree(self.run_dir, ignore_errors=True)


def lifecycle(android, apk, values, facts, shots):
    def shot(path):
        ms, proc = android.cli_timed("screenshot", path)
        reply = proc.stdout.strip()
        if "source=wayland" not in reply or f"width={WIDTH} height={HEIGHT} blank=false" not in reply:
            raise RuntimeError(f"screenshot is not a real Wayland frame: {reply}")
        return ms

    def wait_changed(base, path, start, timeout=60):
        pixels = png_parts(base)[1]
        polls = 0
        while time.monotonic() - start < timeout:
            shot(path)
            polls += 1
            if png_parts(path)[1] != pixels:
                return (time.monotonic() - start) * 1000, polls
        raise RuntimeError(f"screen did not change within {timeout}s")

    shutil.copy(apk, android.run_dir / apk.name)
    (android.run_dir / apk.name).chmod(0o644)
    values["apk_install_ms"] = [android.cli_timed("install", f"/run/blood-droid/{apk.name}")[0]]

    before, idle, after = shots / "before.png", shots / "idle.png", shots / "after.png"
    shot(before)
    start = time.monotonic()
    android.cli("launch", PACKAGE, ".MainActivity")
    values["apk_launch_to_frame_ms"] = [wait_changed(before, after, start)[0]]
    time.sleep(5)

    values["screenshot_ms"] = [shot(idle) for _ in range(5)]
    facts["png_size"] = "x".join(map(str, png_parts(idle)[0][:2]))
    facts["screenshot_source"] = "wayland"
    tap = button_centre(idle)
    facts["tap_xy"] = list(tap)
    android.guest("logcat -c", check=False)
    start = time.monotonic()
    android.cli("tap", *map(str, tap))
    changed_ms, facts["tap_polls"] = wait_changed(idle, after, start)
    values["tap_to_pixel_ms"] = [changed_ms]
    time.sleep(3)
    shot(after)
    facts["tap_diff_pct"] = round(diff_pct(idle, after), 3)
    counts = re.findall(r"BUTTON_TAPPED count=(\d+)", android.guest("logcat -d -s BloodDroidDemo:I"))
    facts["tap_count"] = max(map(int, counts), default=0)
    if facts["tap_count"] != 1 or facts["tap_diff_pct"] <= 0:
        raise RuntimeError(f"expected TAPS: 1 and a pixel diff: {facts['tap_count']}, {facts['tap_diff_pct']}")

    samples = [android.cli_timed("logcat", "20") for _ in range(5)]
    values["logcat_ms"] = [s[0] for s in samples]
    facts["logcat_lines"] = len(samples[-1][1].stdout.splitlines())
    values["host_daemon_rss_post_apk_mib"] = [android.rss_mib()]
    facts["status"] = android.cli("status").stdout.strip()
    if "firewall=unrestricted" not in facts["status"]:
        raise RuntimeError(f"default firewall is not unrestricted: {facts['status']}")
    # Unrestricted leaves no sensor entries, so the probe's last grep exits 1.
    facts["firewall"] = android.guest(FIREWALL_PROBE, check=False).strip().splitlines()
    if not {"true", "false"} & set(facts["firewall"]):
        raise RuntimeError(f"firewall probe did not run: {facts['firewall']}")
    deadline = time.monotonic() + 30
    while True:
        apps = android.cli("apps").stdout.strip()
        if PACKAGE in apps:
            break
        if time.monotonic() > deadline:
            raise RuntimeError(f"`blood-droid apps` never listed {PACKAGE}: {apps}")
        time.sleep(0.5)
    facts["apps"] = apps.splitlines()


# Same guest query for both runtimes (bench_signal.py runs it under Waydroid too).
FIREWALL_PROBE = (f"cmd appops get {PACKAGE} CAMERA; cmd location is-location-enabled --user 0; "
                  "dumpsys sensor_privacy | grep -E 'sensor=|state_type='")


def wait_policy_applied(android, timeout=120):
    deadline = time.monotonic() + timeout
    status = android.cli("status").stdout.strip()
    while "policy=applied" not in status and time.monotonic() < deadline:
        time.sleep(0.2)
        status = android.cli("status").stdout.strip()
    return status


def strict_checks(probe):
    """What `--firewall strict` must show in the guest. A sensor with no dumpsys entry is open."""
    sensors = dict(re.findall(r"sensor=(\d+)\s+state_type=(\d+)", probe))
    return {"camera_appop_ignore": "CAMERA: ignore" in probe,
            "mic_privacy_enabled": sensors.get("1") == "1",
            "camera_privacy_enabled": sensors.get("2") == "1",
            "location_off": "false" in probe.split()}


def strict_probe(binary, bridge, apk, system_img, vendor_img, work, cpuset, hangs, boots=3):
    """`boots` fresh `--firewall strict` boots; a failed check is reported, never retried."""
    rows = []
    for index in range(1, boots + 1):
        android, _ = booted(lambda a: Android(binary, bridge, system_img, vendor_img, work, f"strict{index}-{a}",
                                              cpuset, up_args=("--firewall", "strict")), hangs)
        try:
            wait_policy_applied(android)
            shutil.copy(apk, android.run_dir / apk.name)
            (android.run_dir / apk.name).chmod(0o644)
            install_ms = android.cli_timed("install", f"/run/blood-droid/{apk.name}")[0]
            android.cli("launch", PACKAGE, ".MainActivity")
            time.sleep(5)
            status = wait_policy_applied(android)
            probe = android.guest(FIREWALL_PROBE, check=False)
            checks = strict_checks(probe)
            passed = all(checks.values()) and "firewall=strict" in status and "policy=applied" in status
            rows.append({"boot": index, "loadavg": [round(x, 2) for x in os.getloadavg()],
                         "apk_install_ms": install_ms, "status": status, "probe": probe.strip().splitlines(),
                         "checks": checks, "pass": passed})
            log(f"strict boot {index}: pass={passed} {checks} install {install_ms:.0f} ms")
        finally:
            android.close()
    return rows


def strict_metrics(report, rows):
    report.add("blood-droid strict", "apk_install_ms", "ms", [r["apk_install_ms"] for r in rows],
               notes="`blood-droid install` with --firewall strict, one fresh boot each")
    report.add("blood-droid strict", "boots_passing_all_checks", "count", [sum(r["pass"] for r in rows)],
               notes=f"of {len(rows)} boots: CAMERA ignore, mic and camera sensor privacy on, location off, applied")


def freeze(android, values, facts):
    def toggle(verb, want):
        ms = android.cli_timed(verb)[0]
        paused = run(["docker", "inspect", "-f", "{{.State.Paused}}", android.name]).stdout.strip()
        if paused != want:
            raise RuntimeError(f"`blood-droid {verb}` left Paused={paused}")
        return ms

    time.sleep(3)
    facts["cpu_pct_before_freeze"] = round(android.cpu_pct(), 3)
    toggle("freeze", "true")
    time.sleep(0.2)
    values["frozen_cpu_pct"] = [android.cpu_pct()]
    toggle("thaw", "false")
    pairs = []
    for _ in range(11):
        pairs.append((toggle("freeze", "true"), toggle("thaw", "false")))
        time.sleep(0.3)
    values["freeze_latency_ms"] = [p[0] for p in pairs[1:]]
    values["thaw_latency_ms"] = [p[1] for p in pairs[1:]]
    status = android.cli("status").stdout.strip()
    if "state=Running" not in status or "bridge=true" not in status:
        raise RuntimeError(f"not healthy after thaw: {status}")


def booted(make, hangs, attempts=3):
    """Boot with a clean retry; every hang is recorded."""
    for attempt in range(1, attempts + 1):
        android = make(attempt)
        try:
            return android, android.boot()
        except BootHang as err:
            hangs.append(f"{android.name}: {str(err).splitlines()[0]}")
            log(f"boot hang {attempt}/{attempts}: {err}")
            android.close()
        except BaseException:
            android.close()
            raise
    raise RuntimeError(f"Android did not boot in {attempts} attempts: {hangs}")


def trial(index, binary, bridge, apk, system_img, vendor_img, work, cpuset, hangs):
    android, values = booted(lambda a: Android(binary, bridge, system_img, vendor_img, work,
                                               f"{index}-{a}", cpuset), hangs)
    values = {k: [v] for k, v in values.items()}
    facts = {}
    try:
        time.sleep(15)
        values.update({k: [v] for k, v in android.memory().items()})
        values["idle_cpu_pct"] = [android.cpu_pct()]
        facts["props"] = android.guest(
            "for p in ro.build.version.release ro.hardware.egl ro.hardware.vulkan ro.hardware.gralloc; "
            "do echo $p=$(getprop $p); done; wm size; wm density").splitlines()
        shots = android.run_dir / "shots"
        shots.mkdir()
        lifecycle(android, apk, values, facts, shots)
        freeze(android, values, facts)
    finally:
        android.close()
    return {"values": values, "facts": facts}


def warm_boots(binary, bridge, system_img, vendor_img, work, cpuset, hangs, count=2):
    """One unmeasured boot seeds a /data volume, then `count` restarts on it."""
    volume = f"blood-droid-bench-data-{os.getpid()}"
    cleanup_volumes.add(volume)
    rows = []
    try:
        for index in range(count + 1):
            android, row = booted(lambda a: Android(binary, bridge, system_img, vendor_img, work,
                                                    f"warm{index}-{a}", cpuset, volume), hangs)
            try:
                time.sleep(15 if index == 0 else 2)
            finally:
                android.close()
            if index:
                rows.append(row)
    finally:
        run(["docker", "volume", "rm", "-f", volume], check=False)
        cleanup_volumes.discard(volume)
    return rows


NOTES = {
    "cold_boot_total_s": "docker run -> boot_completed=1, launcher focused, bridge and Wayland client connected",
    "init_to_boot_completed_s": "`exec /init` -> sys.boot_completed=1, polled every 100 ms via nsenter",
    "launcher_focused_s": "`exec /init` -> launcher focused",
    "run_to_boot_completed_s": "docker run -> sys.boot_completed=1",
    "container_anon_ram_mib": "Docker container cgroup (Android + guest bridge + wrapper shell), 15 s after ready",
    "container_working_set_mib": "Docker container cgroup, memory.current - inactive_file",
    "container_memory_current_mib": "Docker container cgroup, includes page cache",
    "host_daemon_rss_mib": "VmRSS of `blood-droid up`, 15 s after ready",
    "host_daemon_rss_post_apk_mib": "VmRSS of `blood-droid up` after install/launch/screenshots/tap/logcat",
    "idle_cpu_pct": "container cgroup cpu.stat over 2 s, percent of one core",
    "frozen_cpu_pct": "container cgroup over 2 s while `blood-droid freeze`",
    "freeze_latency_ms": "`blood-droid freeze` CLI wall time (daemon -> /var/run/docker.sock), 1 warmup",
    "thaw_latency_ms": "`blood-droid thaw` CLI wall time, 1 warmup",
    "apk_install_ms": "`blood-droid install` CLI wall time",
    "apk_launch_to_frame_ms": "`blood-droid launch` -> first changed screenshot (includes screenshot readback)",
    "screenshot_ms": "`blood-droid screenshot`, source=wayland (SurfaceFlinger frame), PNG written",
    "tap_to_pixel_ms": "`blood-droid tap` -> first changed screenshot (includes readback); logcat TAPS: 1 checked",
    "logcat_ms": "`blood-droid logcat 20` via the guest bridge",
}
SECONDS = ("cold_boot_total_s", "init_to_boot_completed_s", "launcher_focused_s", "run_to_boot_completed_s")


def aggregate(report, group, trials, notes):
    for key in dict.fromkeys(k for t in trials for k in t["values"]):
        unit = ("s" if key in SECONDS else "ms" if key.endswith("_ms")
                else "pct" if key.endswith("_pct") else "MiB")
        report.add(group, key, unit, [x for t in trials for x in t["values"].get(key, [])],
                   warmup=1 if key in ("freeze_latency_ms", "thaw_latency_ms") else 0, notes=notes.get(key, ""))


CAVEATS = [
    "Android runs nested in Docker with the scripts/boot-android.sh --full container script (loop-mounted stock "
    "images + OverlayFS, upper dirs on tmpfs), --network=none, not --privileged; /data on a Docker volume.",
    "Software rendering (ANGLE/SwiftShader): the host has no /dev/dri/renderD* device.",
    "Warm host page cache; shared host (see per-trial loadavg and io_psi_avg10).",
]


def warm_metrics(report, rows):
    for key, note in (("cold_boot_total_s", NOTES["cold_boot_total_s"]),
                      ("init_to_boot_completed_s", NOTES["init_to_boot_completed_s"])):
        report.add("blood-droid warm restart", key, "s", [r[key] for r in rows],
                   notes="persisted /data volume; " + note)


def cleanup():
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    for name in list(cleanup_containers):
        run(["docker", "rm", "-f", "-v", name], check=False)
    for daemon in cleanup_daemons:
        if daemon.poll() is None:
            daemon.kill()
            daemon.wait()
    for volume in list(cleanup_volumes):
        run(["docker", "volume", "rm", "-f", volume], check=False)


def on_signal(signum, _frame):
    raise KeyboardInterrupt(f"signal {signum}")


def pinned_cpuset(cpuset):
    node1 = Path("/sys/devices/system/node/node1/cpulist")
    cpuset = cpuset or (node1.read_text().strip() if node1.exists() else None)
    if not cpuset:
        sys.exit("error: no NUMA node 1 on this host; pass --cpuset")
    os.sched_setaffinity(0, parse_cpuset(cpuset))
    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, on_signal)
    return cpuset


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", default=str(BASE_DIR / "android.json"))
    ap.add_argument("--trials", type=int, default=3)
    ap.add_argument("--system-img", default="/tmp/bloodos-aosp/system.img")
    ap.add_argument("--vendor-img", default="/tmp/bloodos-aosp/vendor.img")
    ap.add_argument("--cpuset", default=None)
    args = ap.parse_args()
    if args.trials < 1:
        ap.error("--trials must be >= 1")
    system_img = Path(args.system_img).resolve(strict=True)
    vendor_img = Path(args.vendor_img).resolve(strict=True)
    if not Path("/dev/binderfs/binder").exists():
        sys.exit("error: /dev/binderfs/binder missing (see scripts/host-setup.sh)")
    cpuset = pinned_cpuset(args.cpuset)
    BASE_DIR.mkdir(parents=True, exist_ok=True)

    report, hangs = Report(), []
    try:
        with tempfile.TemporaryDirectory(prefix="bd-android-") as work:
            timestamp = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
            host = host_info(cpuset)
            git_sha = run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"]).stdout.strip()
            artifacts = [artifact("system.img", system_img), artifact("vendor.img", vendor_img)]
            binary, bridge, apk = build_assets(BASE_DIR / "assets")
            artifacts += [artifact("blood-droid", binary), artifact("blood-droid-bridge-android-x86_64", bridge),
                          artifact("BloodDroidDemo.apk", apk)]
            bench_image_strip(report, system_img, bridge, cpuset)
            trials = [trial(i, binary, bridge, apk, system_img, vendor_img, work, cpuset, hangs)
                      for i in range(1, args.trials + 1)]
            aggregate(report, "blood-droid", trials, NOTES)
            warm_metrics(report, warm_boots(binary, bridge, system_img, vendor_img, work, cpuset, hangs))
            strict = strict_probe(binary, bridge, apk, system_img, vendor_img, work, cpuset, hangs)
            strict_metrics(report, strict)
            for path, entry in ((system_img, artifacts[0]), (vendor_img, artifacts[1])):
                if sha256(path) != entry["sha256"]:
                    raise RuntimeError(f"input image changed during the run: {path}")
            host["loadavg_end"] = list(os.getloadavg())
            result = {"schema_version": 1, "suite": "android", "timestamp_utc": timestamp, "git_sha": git_sha,
                      "host": host, "artifacts": artifacts, "metrics": report.metrics, "baselines": [],
                      "facts": [t["facts"] for t in trials], "strict": strict,
                      "caveats": CAVEATS + [f"Boot hangs retried: {len(hangs)}. {hangs}"]}
            Path(args.out).parent.mkdir(parents=True, exist_ok=True)
            Path(args.out).write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
            log(f"wrote {args.out}")
    finally:
        cleanup()


if __name__ == "__main__":
    main()
