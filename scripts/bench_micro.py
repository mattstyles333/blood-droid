#!/usr/bin/env python3
"""Host micro-benchmarks for blood-droid (no Android, no root).

Writes a schema_version 1 JSON report. Stdlib only. Every process, cgroup and
run directory created here is removed on exit; binaries stay in --build-dir.
"""

import argparse
import contextlib
import datetime
import hashlib
import json
import math
import os
import platform
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BLOOD = str(ROOT / "tools" / "blood.sh")
CC = os.environ.get("BLOOD_CC") or shutil.which("clang") or shutil.which("gcc") or "cc"
RESOLUTIONS = ((360, 640), (412, 915), (1080, 1920))

metrics = []
caveats = []


def now():
    return time.monotonic_ns()


def ms_since(t0):
    return (now() - t0) / 1e6


def add(group, name, unit, samples, warmup, notes):
    xs = sorted(samples)
    n = len(xs)
    m = {
        "group": group,
        "name": name,
        "unit": unit,
        "n": n,
        "warmup": warmup,
        "median": round(statistics.median(xs), 4),
        "p95": round(xs[min(n - 1, math.ceil(0.95 * n) - 1)], 4),
        "min": round(xs[0], 4),
        "max": round(xs[-1], 4),
        "notes": notes,
    }
    metrics.append(m)
    print(f"  [{group}] {name}: median {m['median']} {unit} (n={n})", file=sys.stderr, flush=True)


def sample(fn, n, warmup):
    out = []
    for i in range(warmup + n):
        t0 = now()
        fn()
        dt = ms_since(t0)
        if i >= warmup:
            out.append(dt)
    return out


def run(cmd, timeout=600, env=None):
    r = subprocess.run(cmd, cwd=ROOT, env=env, timeout=timeout, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"{cmd} exited {r.returncode}: {(r.stdout + r.stderr)[-2000:]}")
    return r.stdout


def timed_rss(cmd, timeout=600, env=None):
    """Wall ms, peak RSS (MiB) and stdout. GNU time forks from a tiny process,
    so the RSS is not floored at this Python process's size."""
    with tempfile.NamedTemporaryFile("r") as f:
        t0 = now()
        proc = subprocess.Popen(["/usr/bin/time", "-f", "%M", "-o", f.name, *cmd], cwd=ROOT, env=env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            out, _ = proc.communicate(timeout=timeout)
        except BaseException:
            # The whole group, so background processes started by cmd die too.
            with contextlib.suppress(ProcessLookupError):
                os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
            raise
        dt = ms_since(t0)
        if proc.returncode != 0:
            raise RuntimeError(f"{cmd} exited {proc.returncode}: {out[-2000:]}")
        return dt, int(f.read().split()[-1]) / 1024, out


def stop(proc):
    if proc.poll() is None:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(proc.pid, signal.SIGTERM)
        try:
            proc.wait(5)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()


def rpc(run_dir, req):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(20)
        s.connect(f"{run_dir}/ctrl.sock")
        s.sendall((json.dumps(req, separators=(",", ":")) + "\n").encode())
        buf = bytearray()
        while not buf.endswith(b"\n"):
            chunk = s.recv(65536)
            if not chunk:
                raise RuntimeError("ctrl.sock closed before reply")
            buf += chunk
    resp = json.loads(buf)
    if not resp["ok"]:
        raise RuntimeError(f"rpc {req['cmd']} failed: {resp['error']}")
    return resp["payload"]


@contextlib.contextmanager
def daemon(binary, tmp, on_ready=None):
    """`up --demo` in a private run dir; yields (run_dir, cold-start ms)."""
    run_dir = tempfile.mkdtemp(prefix="r", dir=tmp)
    t0 = now()
    proc = subprocess.Popen([binary, "up", "--demo", "--run-dir", run_dir], stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, start_new_session=True)
    try:
        while True:
            if proc.poll() is not None:
                raise RuntimeError(f"daemon exited {proc.returncode}")
            try:
                rpc(run_dir, {"cmd": "status"})
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if ms_since(t0) > 15000:
                    raise RuntimeError("daemon not ready within 15 s")
                time.sleep(0.0002)
        yield run_dir, ms_since(t0)
        rpc(run_dir, {"cmd": "down"})
        proc.wait(10)
    finally:
        stop(proc)
        shutil.rmtree(run_dir, ignore_errors=True)


def bench_build(build, tmp):
    bins = {"blood-droid": build / "blood-droid", "blood-droid-tear": build / "blood-droid-tear",
            "wayland_bench_client": build / "wayland_bench_client"}
    run([BLOOD, "build", "--opt", "3", "--lto", "full", "droid_cli.main", "-o", str(bins["blood-droid"])], 1800)
    run([BLOOD, "build", "droid_tear.main", "-o", str(bins["blood-droid-tear"])], 1800)
    run([CC, "-Wall", "-Wextra", "-Werror", "-O2", "tests/wayland_bench_client.c", "-o",
         str(bins["wayland_bench_client"])])
    artifacts = []
    for name, p in bins.items():
        data = p.read_bytes()
        artifacts.append({"name": name, "path": str(p), "bytes": len(data),
                          "sha256": hashlib.sha256(data).hexdigest()})
        if name != "wayland_bench_client":
            add("build", f"size {name}", "bytes", [len(data)], 0,
                "file size on disk; blood-droid built --opt 3 --lto full as in the Dockerfile")
    return {k: str(v) for k, v in bins.items()}, artifacts


def bench_rpc(droid, tmp):
    cases = (("status", {"cmd": "status"}), ("tap", {"cmd": "tap", "x": 100, "y": 200}),
             ("firewall", {"cmd": "firewall-get"}))
    with daemon(droid, tmp) as (rd, _):
        for name, req in cases:
            extra = "; tap is the RPC ack only (no Wayland client or bridge attached)" if name == "tap" else ""
            add("rpc", f"direct ctrl.sock {name}", "ms", sample(lambda: rpc(rd, req), 200, 20), 20,
                f"connect+request+reply from Python, back to back{extra}")


def bench_wayland(droid, client, tmp):
    for w, h in RESOLUTIONS:
        with daemon(droid, tmp) as (rd, _):
            res = json.loads(run([client, "--socket", f"{rd}/wayland-0", "--width", str(w), "--height", str(h),
                                  "--frames", "100", "--warmup", "10"]))
            lat = res["latencies_us"]
            if len(lat) != 100:
                raise RuntimeError("wayland client returned wrong sample count")
            size = f"{w}x{h}"
            note = ("attach+damage+frame+commit+sync until both wl_callback.done; server copies and converts the "
                    "wl_shm ARGB8888 buffer before replying; one reused gradient buffer")
            add("wayland", f"wl_shm frame latency {size}", "ms", [v / 1000 for v in lat], 10, note)
            add("wayland", f"wl_shm frame rate {size}", "fps", [1e6 / v for v in lat], 10,
                f"per-frame 1/latency (p95 is the fast end); aggregate over the run {res['fps']} fps; " + note)
            add("wayland", f"wl_shm pixel throughput {size}", "MB/s", [w * h * 4 / v for v in lat], 10,
                "width*height*4 bytes / frame latency, 1 MB = 1e6 bytes (p95 is the fast end)")
            if (w, h) == (360, 640):
                continue
            png = f"{rd}/shot.png"

            def shot():
                out = run([droid, "screenshot", png, "--run-dir", rd])
                # The Wayland path reports dimensions; the bridge path reports source=android-screencap.
                if not out.startswith(f"source=wayland width={w} height={h} blank=false"):
                    raise RuntimeError(f"screenshot did not come from the Wayland frame: {out}")

            xs = sample(shot, 20, 2)
            data = Path(png).read_bytes()
            if not data.startswith(b"\x89PNG\r\n\x1a\n"):
                raise RuntimeError("screenshot is not a PNG")
            add("wayland", f"blood-droid screenshot PNG {size}", "ms", xs, 2,
                f"CLI round trip incl. blank check, PNG encode and file write; source = Wayland wl_shm frame "
                f"(gradient, {len(data)} byte PNG)")


def bench_tear(tear):
    wall, rss = [], []
    for i in range(6):
        dt, mib, out = timed_rss([tear, "--self-check"])
        if "PASS: 200 trials, 0 violations" not in out:
            raise RuntimeError(f"tear self-check output unexpected: {out}")
        if i >= 1:
            wall.append(dt / 1000)
            rss.append(mib)
    note = "--self-check: 200 trials x 48 model steps in-process (Sys.Fake); not the Tear model checker itself"
    add("tear", "self-check wall time", "s", wall, 1, note)
    add("tear", "self-check peak RSS", "MiB", rss, 1, "GNU time %M")


def cpu_list(spec):
    cpus = set()
    for part in spec.split(","):
        lo, _, hi = part.partition("-")
        cpus.update(range(int(lo), int(hi or lo) + 1))
    return cpus


def meminfo(key):
    for line in Path("/proc/meminfo").read_text().splitlines():
        if line.startswith(key + ":"):
            return int(line.split()[1]) // 1024
    raise RuntimeError(f"{key} missing from /proc/meminfo")


def host_info(cpuset):
    cpu = next(l.split(":", 1)[1].strip() for l in Path("/proc/cpuinfo").read_text().splitlines()
               if l.startswith("model name"))
    psi = Path("/proc/pressure/io").read_text().split("avg10=")[1].split()[0]
    try:
        docker = run(["docker", "version", "--format", "{{.Client.Version}}"], 30).strip()
    except (OSError, RuntimeError, subprocess.TimeoutExpired):
        docker = "unavailable"
    return {
        "os": platform.freedesktop_os_release()["PRETTY_NAME"],
        "kernel": platform.release(),
        "cpu_model": cpu,
        "cores_logical": os.cpu_count(),
        "ram_total_mib": meminfo("MemTotal"),
        "ram_avail_mib": meminfo("MemAvailable"),
        "cpuset_pin": cpuset,
        "loadavg_start": list(os.getloadavg()),
        "loadavg_end": [],
        "io_psi_avg10": float(psi),
        "docker_version": docker,
        "blood_version": run([BLOOD, "--version"]).split()[1],
    }


def interrupted(signum, _frame):
    raise KeyboardInterrupt(f"signal {signum}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", default="/tmp/blood-droid-bench/micro.json")
    ap.add_argument("--build-dir", default=str(ROOT / "build"))
    ap.add_argument("--cpuset", help="CPU list, default NUMA node 0")
    a = ap.parse_args()
    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, interrupted)
    cpuset = a.cpuset or Path("/sys/devices/system/node/node0/cpulist").read_text().strip()
    # Same effect as `taskset -c`; every child inherits it.
    os.sched_setaffinity(0, cpu_list(cpuset))
    out = Path(a.out).resolve()
    build = Path(a.build_dir).resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    build.mkdir(parents=True, exist_ok=True)

    host = host_info(cpuset)
    sha = run(["git", "rev-parse", "--short", "HEAD"]).strip()
    if run(["git", "status", "--porcelain"]).strip():
        sha += "-dirty"
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    # Short prefix: Unix socket paths are limited to 107 bytes.
    with tempfile.TemporaryDirectory(prefix="bdm-", dir="/tmp") as tmp:
        bins, artifacts = bench_build(build, tmp)
        droid = bins["blood-droid"]
        bench_rpc(droid, tmp)
        bench_wayland(droid, bins["wayland_bench_client"], tmp)
        bench_tear(bins["blood-droid-tear"])

    host["loadavg_end"] = list(os.getloadavg())
    report = {
        "schema_version": 1,
        "suite": "micro",
        "timestamp_utc": stamp,
        "git_sha": sha,
        "host": host,
        "artifacts": artifacts,
        "metrics": metrics,
        "baselines": [],
        "caveats": [
            "Shared, loaded host: processes are pinned to the listed CPUs but those CPUs are not reserved.",
            "Warm host page cache; dropping kernel caches requires root.",
            "Micro suite: no Android; the daemon is `up --demo` and Wayland frames come from a test client.",
            "Micro CPUs are on NUMA node 0, which has no local RAM on this host (memory access is remote).",
            "Micro latencies are timed by the Python harness, except Wayland frames, timed by the C client.",
            *caveats,
        ],
    }
    tmp_out = out.with_suffix(".tmp")
    tmp_out.write_text(json.dumps(report, indent=2) + "\n")
    tmp_out.replace(out)
    print(f"wrote {out}: {len(metrics)} metrics")


if __name__ == "__main__":
    main()
