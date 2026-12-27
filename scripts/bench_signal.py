#!/usr/bin/env python3
"""Head-to-head blood-droid vs Waydroid (LXC) with alternating paired trials.

blood-droid 1, Waydroid 1, blood-droid 2, Waydroid 2, ... on the same LineageOS
20.0 images, APK, 412x915 @ 180 dpi and CPU set, so shared-host load drift hits
both alike. blood-droid runs its default (unrestricted) firewall there. Also
runs bench_micro.py, blood-droid warm restarts and three `--firewall strict`
boots. Writes
signal.json, plus android.json, waydroid.json and micro.json beside it.
"""

import argparse
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # survives python3 -I
import bench_android as ba  # noqa: E402
import bench_waydroid as bw  # noqa: E402

SCRIPTS = Path(__file__).resolve().parent


def log(msg):
    print(f"[bench-signal] {msg}", file=sys.stderr, flush=True)


def waydroid_inner(args):
    """bench_waydroid's inner trial, plus post-APK daemon RSS and the firewall probe."""
    original = bw.lifecycle

    def lifecycle(apk, out):
        original(apk, out)
        out["values"]["host_daemon_rss_post_apk_mib"] = [bw.memory()[0]["host_daemon_rss_mib"]]
        out["facts"]["firewall"] = bw.attach(ba.FIREWALL_PROBE, check=False).splitlines()

    bw.lifecycle = lifecycle
    args.freeze = True
    bw.inner(args)


def waydroid_trial(index, cpuset, system_img, vendor_img, apk, hangs, attempts=3):
    for attempt in range(1, attempts + 1):
        name = f"blood-droid-bench-waydroid-{os.getpid()}-{index}-{attempt}"
        images = "/etc/waydroid-extra/images"
        cmd = ["docker", "run", "-d", "--name", name, *bw.docker_flags(cpuset), "-v", "/var/lib/waydroid",
               "-v", f"{system_img}:{images}/system.img:ro", "-v", f"{vendor_img}:{images}/vendor.img:ro",
               "-v", f"{SCRIPTS}:/bench:ro", "-v", f"{apk}:/apk/demo.apk:ro", bw.IMAGE, "sleep", "900"]
        ba.cleanup_containers.add(name)
        try:
            launched = ba.clock()
            ba.run(cmd)
            proc = ba.run(["docker", "exec", name, "python3", "-I", "-B", "/bench/bench_signal.py",
                           "--waydroid-inner", "--apk", "/apk/demo.apk", "--width", ba.WIDTH,
                           "--height", ba.HEIGHT], check=False, timeout=660)
        finally:
            ba.run(["docker", "rm", "-f", "-v", name], check=False)
            ba.cleanup_containers.discard(name)
        try:
            out = json.loads(proc.stdout.strip().splitlines()[-1])
        except (IndexError, ValueError):
            out = {"error": f"inner run exited {proc.returncode}: {proc.stderr[-2000:]}"}
        if "error" not in out:
            marks = out["marks"]
            out["values"].update({
                "cold_boot_total_s": [max(marks["boot_completed"], marks["launcher"]) - launched],
                "init_to_boot_completed_s": [marks["boot_completed"] - marks["container_start"]],
                "launcher_focused_s": [marks["launcher"] - marks["container_start"]],
                "run_to_boot_completed_s": [marks["boot_completed"] - launched],
            })
            return {"values": out["values"], "facts": out["facts"]}
        # Only a boot that never finished is retried; anything else is a real failure.
        if "boot" not in out["error"] and "launcher" not in out["error"]:
            raise RuntimeError(f"waydroid trial {index}: {out['error']}\n{out.get('logs')}")
        hangs.append(f"{name}: {out['error'][:200]}")
        log(f"waydroid boot hang {attempt}/{attempts}: {out['error']}")
    raise RuntimeError(f"waydroid did not boot in {attempts} attempts: {hangs}")


def paired(runner, index, system):
    before = {"trial": index, "runtime": system, "started_utc": time.strftime("%H:%M:%SZ", time.gmtime()),
              "loadavg": [round(x, 2) for x in os.getloadavg()], "io_psi_avg10": ba.io_psi()}
    log(f"{system} trial {index}: loadavg {before['loadavg']} io_psi {before['io_psi_avg10']}")
    out = runner()
    before["loadavg_end"] = [round(x, 2) for x in os.getloadavg()]
    log(f"{system} trial {index} done: { {k: round(v[0], 2) for k, v in out['values'].items()} }")
    return {**before, **out}


def write(path, result):
    Path(path).write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    log(f"wrote {path}")


def host_main(args):
    system_img = Path(args.system_img).resolve(strict=True)
    vendor_img = Path(args.vendor_img).resolve(strict=True)
    if not Path("/dev/binderfs/binder").exists():
        sys.exit("error: /dev/binderfs/binder missing (see scripts/host-setup.sh)")
    out = Path(args.out).resolve()
    out_dir = out.parent
    out_dir.mkdir(parents=True, exist_ok=True)

    # Micro suite first, on node 0 CPUs, away from the Android set.
    micro_path = out_dir / "micro.json"
    micro_path.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix="bd-micro-build-") as build:
        subprocess.run(["taskset", "-c", args.micro_cpuset, sys.executable, str(SCRIPTS / "bench_micro.py"),
                        "--cpuset", args.micro_cpuset, "--build-dir", build, "--out", str(micro_path)], check=True)
    micro = json.loads(micro_path.read_text())

    cpuset = ba.pinned_cpuset(args.cpuset)
    hangs = []
    try:
        with tempfile.TemporaryDirectory(prefix="bd-signal-") as work:
            timestamp = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
            host = ba.host_info(cpuset)
            git_sha = ba.run(["git", "-C", ba.REPO, "rev-parse", "--short", "HEAD"]).stdout.strip()
            if ba.run(["git", "-C", ba.REPO, "status", "--porcelain"]).stdout.strip():
                git_sha += "-dirty"
            log("hashing input images")
            artifacts = [ba.artifact("system.img", system_img), ba.artifact("vendor.img", vendor_img)]
            binary, bridge, apk = ba.build_assets(ba.BASE_DIR / "assets")
            artifacts += [ba.artifact("blood-droid", binary),
                          ba.artifact("blood-droid-bridge-android-x86_64", bridge),
                          ba.artifact("BloodDroidDemo.apk", apk)]
            with tempfile.TemporaryDirectory(prefix="waydroid-ctx-") as context:
                ba.run(["docker", "build", "-q", "-t", bw.IMAGE, "-f",
                        SCRIPTS / "bench-waydroid.Dockerfile", context], timeout=1800)
            strip = ba.Report()
            ba.bench_image_strip(strip, system_img, bridge, cpuset)

            rows = []
            for index in range(1, args.trials + 1):
                rows.append(paired(lambda: ba.trial(index, binary, bridge, apk, system_img, vendor_img, work,
                                                    cpuset, hangs), index, "blood-droid"))
                rows.append(paired(lambda: waydroid_trial(index, cpuset, system_img, vendor_img, apk, hangs),
                                   index, "waydroid"))
            warm = ba.warm_boots(binary, bridge, system_img, vendor_img, work, cpuset, hangs)
            strict = ba.strict_probe(binary, bridge, apk, system_img, vendor_img, work, cpuset, hangs)

            for path, entry in ((system_img, artifacts[0]), (vendor_img, artifacts[1])):
                if ba.sha256(path) != entry["sha256"]:
                    raise RuntimeError(f"input image changed during the run: {path}")
            host["loadavg_end"] = list(os.getloadavg())

            sides = {name: [r for r in rows if r["runtime"] == name] for name in ("blood-droid", "waydroid")}
            bd, wd = ba.Report(), ba.Report()
            ba.aggregate(bd, "blood-droid", sides["blood-droid"], ba.NOTES)
            ba.warm_metrics(bd, warm)
            ba.strict_metrics(bd, strict)
            bd.add("blood-droid", "host_runtime_bytes", "bytes", [artifacts[2]["bytes"]],
                   notes="the blood-droid binary; excludes Docker and the helper image")
            helper = ba.run(["docker", "image", "inspect", "-f", "{{.Size}}", ba.HELPER_IMAGE]).stdout.strip()
            bd.add("blood-droid", "helper_image_bytes", "bytes", [int(helper)],
                   notes="Docker image (ubuntu:24.04 + mount/strip tools) this boot path runs in")
            ba.aggregate(wd, "waydroid", sides["waydroid"], {
                **bw.NOTES,
                "host_daemon_rss_post_apk_mib": "same VmRSS sum after the APK lifecycle",
                "run_to_boot_completed_s": "docker run -> sys.boot_completed=1",
                "launcher_focused_s": "`waydroid container start` -> launcher focused"})
            added, closure, count, versions = bw.installed_bytes()
            wd.add("waydroid", "host_runtime_bytes", "bytes", [added],
                   notes=f"dpkg Installed-Size of {count} packages added over ubuntu:24.04 ({', '.join(versions)})")
            wd.add("waydroid", "host_runtime_closure_bytes", "bytes", [closure],
                   notes="same closure including packages ubuntu:24.04 already ships")

            caveats = ba.CAVEATS + [
                "Alternating paired trials (blood-droid, Waydroid, ...); Waydroid + LXC + weston also nested in "
                "Docker (apparmor/seccomp unconfined, writable cgroups, loop devices).",
                f"Both at {ba.WIDTH}x{ba.HEIGHT} @ {ba.DENSITY} dpi on CPUs {cpuset}.",
                "cold_boot_total_s for Waydroid includes dbus, weston and offline `waydroid init -f` + `upgrade -o`; "
                "for blood-droid it includes starting the daemon.",
                "launch and tap timings include screenshot readback: blood-droid reads its Wayland frame, Waydroid "
                "runs `screencap` inside Android.",
                f"Boot hangs retried: {len(hangs)}. {hangs}",
            ]
            base = {"schema_version": 1, "timestamp_utc": timestamp, "git_sha": git_sha, "host": host,
                    "artifacts": artifacts, "baselines": []}
            facts = {name: [r["facts"] for r in side] for name, side in sides.items()}
            write(out_dir / "android.json", {**base, "suite": "android", "metrics": bd.metrics + strip.metrics,
                                             "facts": facts["blood-droid"], "strict": strict,
                                              "caveats": caveats})
            write(out_dir / "waydroid.json", {**base, "suite": "waydroid", "metrics": wd.metrics,
                                              "facts": facts["waydroid"], "caveats": caveats})
            write(out, {**base, "suite": "signal", "trials": rows, "warm_restarts": warm, "strict": strict,
                        "boot_hangs": hangs,
                        "micro": {k: micro[k] for k in ("timestamp_utc", "git_sha", "host", "artifacts")},
                        "metrics": bd.metrics + wd.metrics + strip.metrics + micro["metrics"],
                        "baselines": [{"name": "waydroid", "status": "measured",
                                       "reason": f"{', '.join(versions)} in Docker, {args.trials} paired trials"}],
                        "caveats": caveats + micro["caveats"]})
    finally:
        ba.cleanup()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", default=str(ba.BASE_DIR / "signal.json"))
    ap.add_argument("--trials", type=int, default=3)
    ap.add_argument("--system-img", default="/tmp/bloodos-aosp/system.img")
    ap.add_argument("--vendor-img", default="/tmp/bloodos-aosp/vendor.img")
    ap.add_argument("--cpuset", default=None)
    ap.add_argument("--micro-cpuset", default="0-5,48-53")
    ap.add_argument("--waydroid-inner", action="store_true", help=argparse.SUPPRESS)
    ap.add_argument("--apk", help=argparse.SUPPRESS)
    ap.add_argument("--width", type=int, help=argparse.SUPPRESS)
    ap.add_argument("--height", type=int, help=argparse.SUPPRESS)
    args = ap.parse_args()
    if args.trials < 1:
        ap.error("--trials must be >= 1")
    waydroid_inner(args) if args.waydroid_inner else host_main(args)


if __name__ == "__main__":
    main()
