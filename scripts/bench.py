#!/usr/bin/env python3
"""Run the blood-droid benchmark suites and render their JSON as Markdown.

  bench.py --micro | --android | --all | --signal  [--out-dir DIR]
  bench.py --render [--micro-json PATH] [--android-json PATH]
           [--out-doc PATH] [--out-readme-section PATH]

Rendering reads only the schema_version 1 JSON files, so the same inputs
always produce the same Markdown.
"""

import argparse
import json
import math
import signal
import subprocess
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
DEFAULT_OUT_DIR = "/tmp/blood-droid-bench"
SCHEMA_VERSION = 1

GROUP_TITLES = {
    "build": "Build & binary size",
    "cli": "CLI startup",
    "daemon": "Daemon startup",
    "rpc": "Control socket RPC",
    "wayland": "Wayland wl_shm frames & screenshot",
    "bridge": "C bridge (test mode)",
    "proof_suite": "Proof suite",
    "tear": "Tear v4 model checker",
    "cgroup_kernel": "Kernel cgroup v2 freeze/thaw",
    "image_strip": "Image strip decomposition",
    "docker_floor": "Docker startup floor",
    "android_boot": "Android 13 cold boot",
    "android_memory": "Android 13 memory",
    "android_freeze_docker": "Android 13 Docker pause/unpause (not `blood-droid freeze`)",
    "android_apk": "Android 13 APK lifecycle",
    "blood-droid": "blood-droid (Android 13, 412x915)",
    "blood-droid warm restart": "blood-droid warm restart (persisted /data)",
    "waydroid": "Waydroid + LXC (Android 13, 412x915)",
}

README_SECTIONS = (
    ("Host runtime, Wayland & IPC",
     ("build", "cli", "daemon", "rpc", "wayland", "bridge", "proof_suite", "tear",
      "cgroup_kernel")),
    ("Image strip decomposition", ("image_strip",)),
    ("Real Android 13: boot, memory & APK lifecycle",
     ("docker_floor", "android_boot", "android_memory", "android_freeze_docker",
      "android_apk")),
)

UNIT_DECIMALS = {
    "ms": 2, "us": 1, "s": 2, "fps": 1, "MB/s": 1, "trials/s": 1,
    "steps/s": 1, "MiB": 2, "bytes": 0, "pct": 1, "count": 0,
}

# Host keys in display order, with their type. A null value means "unknown".
HOST_FIELDS = (
    ("os", "OS", "str"),
    ("kernel", "Kernel", "str"),
    ("cpu_model", "CPU", "str"),
    ("cores_logical", "Logical cores", "count"),
    ("ram_total_mib", "RAM total (MiB)", "count"),
    ("ram_avail_mib", "RAM available (MiB)", "count"),
    ("cpuset_pin", "CPU pinning", "str"),
    ("loadavg_start", "Load average at start", "numbers"),
    ("loadavg_end", "Load average at end", "numbers"),
    ("io_psi_avg10", "I/O PSI avg10", "number"),
    ("docker_version", "Docker", "str"),
    ("blood_version", "Blood", "str"),
)


class SchemaError(Exception):
    pass


# --- validation -------------------------------------------------------------

def require(obj, key, kind, where):
    """Return obj[key], failing if it is missing or not of the given kind."""
    if key not in obj:
        raise SchemaError(f"{where}: missing required key '{key}'")
    value = obj[key]
    if kind == "str":
        ok, want = isinstance(value, str), "a string"
    elif kind == "text":
        ok, want = isinstance(value, str) and value.strip() != "", "a non-empty string"
    elif kind == "count":
        ok = type(value) is int and value >= 0
        want = "a non-negative integer"
    elif kind == "number":
        ok = type(value) in (int, float) and math.isfinite(value)
        want = "a finite number"
    elif kind == "numbers":
        ok = isinstance(value, list) and all(
            v is None or (type(v) in (int, float) and math.isfinite(v)) for v in value)
        want = "an array of finite numbers"
    elif kind == "list":
        ok, want = isinstance(value, list), "an array"
    else:
        ok, want = isinstance(value, dict), "an object"
    if not ok:
        raise SchemaError(f"{where}: key '{key}' must be {want}, got {value!r:.80}")
    return value


def require_items(data, key, path):
    """Yield (item, location) for an array of objects."""
    for index, item in enumerate(require(data, key, "list", path)):
        where = f"{path}: {key}[{index}]"
        if not isinstance(item, dict):
            raise SchemaError(f"{where}: must be an object, got {item!r:.80}")
        yield item, where


def load_result(path, suite):
    try:
        with open(path, encoding="utf-8") as handle:
            data = json.load(handle)
    except OSError as err:
        raise SchemaError(f"{path}: cannot read: {err.strerror}") from err
    except ValueError as err:
        raise SchemaError(f"{path}: invalid UTF-8 JSON: {err}") from err
    if not isinstance(data, dict):
        raise SchemaError(f"{path}: top level must be an object")

    version = data.get("schema_version")
    if type(version) is not int or version != SCHEMA_VERSION:
        raise SchemaError(
            f"{path}: unsupported schema_version {version!r} (expected {SCHEMA_VERSION})")
    found = require(data, "suite", "text", path)
    if found != suite:
        raise SchemaError(f"{path}: suite is '{found}', expected '{suite}'")
    require(data, "timestamp_utc", "text", path)
    require(data, "git_sha", "text", path)

    host = require(data, "host", "object", path)
    for key, _, kind in HOST_FIELDS:
        if key not in host:
            raise SchemaError(f"{path}: host: missing required key '{key}'")
        if host[key] is not None:
            require(host, key, kind, f"{path}: host")

    for item, where in require_items(data, "artifacts", path):
        require(item, "name", "text", where)
        require(item, "path", "text", where)
        require(item, "bytes", "count", where)
        require(item, "sha256", "text", where)

    for item, where in require_items(data, "metrics", path):
        require(item, "group", "text", where)
        require(item, "name", "text", where)
        unit = require(item, "unit", "text", where)
        if unit not in UNIT_DECIMALS:
            raise SchemaError(f"{where}: unknown unit '{unit}'")
        require(item, "n", "count", where)
        require(item, "warmup", "count", where)
        for key in ("median", "p95", "min", "max"):
            require(item, key, "number", where)
        require(item, "notes", "str", where)

    for item, where in require_items(data, "baselines", path):
        require(item, "name", "text", where)
        require(item, "status", "text", where)
        require(item, "reason", "str", where)

    for index, caveat in enumerate(require(data, "caveats", "list", path)):
        if not isinstance(caveat, str):
            raise SchemaError(f"{path}: caveats[{index}]: must be a string")
    return data


# --- formatting -------------------------------------------------------------

def format_number(value, unit):
    decimals = UNIT_DECIMALS[unit]
    if decimals == 0 and value != int(value):
        decimals = 1
    # Never print a real non-zero measurement as zero.
    if value != 0 and round(value, decimals) == 0:
        return f"{value:.3g}"
    return f"{value:,.{decimals}f}"


def format_value(value, unit):
    suffix = "%" if unit == "pct" else f" {unit}"
    return format_number(value, unit) + suffix


def cell(value):
    """Make any value safe inside a Markdown table cell or list item."""
    text = " ".join(str(value).split())
    return text.replace("<", "&lt;").replace("|", "\\|")


def host_value(key, value):
    if value is None:
        return "unknown"
    if isinstance(value, list):
        return ", ".join("unknown" if v is None else str(v) for v in value)
    if key in ("ram_total_mib", "ram_avail_mib") and type(value) in (int, float):
        return f"{value:,}"
    return str(value)


def table(headers, rows, right=()):
    lines = [
        "| " + " | ".join(headers) + " |",
        "|" + "|".join("---:" if i in right else "---" for i in range(len(headers))) + "|",
    ]
    lines += ["| " + " | ".join(row) + " |" for row in rows]
    return "\n".join(lines)


def grouped_metrics(results):
    """Metrics by group: contract groups first, then extras as first seen."""
    groups = {}
    for result in results:
        for metric in result["metrics"]:
            groups.setdefault(metric["group"], []).append(metric)
    order = [g for g in GROUP_TITLES if g in groups]
    order += [g for g in groups if g not in GROUP_TITLES]
    return {g: groups[g] for g in order}


def group_title(group):
    return GROUP_TITLES.get(group) or cell(group.replace("_", " ").capitalize())


def unique(items):
    return list(dict.fromkeys(items))


def environment_table(results):
    rows = [["Suite run (UTC)"] + [cell(r["timestamp_utc"]) for r in results],
            ["Git SHA"] + [f"`{cell(r['git_sha'])}`" for r in results]]
    for key, label, _ in HOST_FIELDS:
        rows.append([label] + [cell(host_value(key, r["host"][key])) for r in results])
    return table(["Property"] + [f"{cell(r['suite'])} suite" for r in results], rows)


def baseline_rows(results):
    return unique(
        (cell(b["name"]), cell(b["status"]), cell(b["reason"]))
        for r in results for b in r["baselines"])


def caveat_list(results):
    caveats = unique(cell(c) for r in results for c in r["caveats"])
    return "\n".join(f"- {c}" for c in caveats) or "None recorded."


def baseline_table(results):
    rows = [list(row) for row in baseline_rows(results)]
    return table(["Baseline", "Status", "Reason"], rows) if rows else "None recorded."


def reproduction(results):
    suites = [r["suite"] for r in results]
    run = "--all" if len(suites) > 1 else f"--{suites[0]}"
    inputs = " ".join(f"--{s}-json {DEFAULT_OUT_DIR}/{s}.json" for s in suites)
    return "\n".join([
        "Run from the repository root:",
        "",
        "```sh",
        f"python3 scripts/bench.py {run}",
        f"python3 scripts/bench.py --render {inputs} \\",
        "  --out-doc docs/benchmarks.md",
        "```",
    ])


def render_doc(results):
    parts = ["# blood-droid benchmarks",
             "## Environment & hardware",
             environment_table(results),
             "## Artifact hashes"]
    artifacts = [
        [cell(r["suite"]), cell(a["name"]), f"`{cell(a['path'])}`", f"{a['bytes']:,}",
         f"`{cell(a['sha256'])}`"]
        for r in results for a in r["artifacts"]]
    parts.append(table(["Suite", "Artifact", "Path", "Bytes", "SHA-256"], artifacts, {3})
                 if artifacts else "None recorded.")
    parts += ["## Baselines", baseline_table(results), "## Results"]
    for group, metrics in grouped_metrics(results).items():
        rows = [
            [cell(m["name"]), f"{m['n']:,}", f"{m['warmup']:,}",
             *(format_value(m[k], m["unit"]) for k in ("median", "p95", "min", "max")),
             cell(m["notes"])]
            for m in metrics]
        parts += [f"### {group_title(group)}",
                  table(["Metric", "n", "Warmup", "Median", "p95", "Min", "Max", "Notes"],
                        rows, set(range(1, 7)))]
    parts += ["## Caveats", caveat_list(results),
              "## Reproduction", reproduction(results)]
    return "\n\n".join(parts) + "\n"


def render_summary(results):
    parts = ["## Benchmarks"]
    groups = grouped_metrics(results)
    known = {g for _, members in README_SECTIONS for g in members}
    extras = tuple(g for g in groups if g not in known)
    for title, members in (*README_SECTIONS, ("Other", extras)):
        rows = [
            [group_title(group), cell(m["name"]), format_value(m["median"], m["unit"]),
             format_value(m["p95"], m["unit"]), f"{m['n']:,}", cell(m["notes"])]
            for group in members for m in groups.get(group, ())]
        if rows:
            parts += [f"### {title}",
                      table(["Area", "Metric", "Median", "p95", "n", "Notes"], rows,
                            {2, 3, 4})]

    environment = []
    for r in results:
        host = {key: cell(host_value(key, r["host"][key])) for key, _, _ in HOST_FIELDS}
        environment.append(
            f"- **{cell(r['suite'])}** ({cell(r['timestamp_utc'])}, "
            f"`{cell(r['git_sha'])}`): {host['cpu_model']}, "
            f"{host['cores_logical']} logical cores, {host['ram_total_mib']} MiB RAM, "
            f"{host['os']}, kernel {host['kernel']}, CPUs {host['cpuset_pin']}")
    parts += ["### Environment", "\n".join(environment)]
    baselines = baseline_rows(results)
    if baselines:
        parts += ["### Baselines",
                  "\n".join(f"- {n}: {s}. {why}".rstrip() for n, s, why in baselines)]
    parts += ["### Caveats", caveat_list(results),
              "Full percentiles, artifact hashes and reproduction steps: "
              "[docs/benchmarks.md](docs/benchmarks.md)."]
    return "\n\n".join(parts) + "\n"


def render(inputs, out_doc, out_readme):
    results = [load_result(path, suite) for suite, path in inputs]
    outputs = [(out_doc, render_doc), (out_readme, render_summary)]
    outputs = [(path, renderer(results)) for path, renderer in outputs if path]
    if not outputs:
        sys.stdout.write(render_summary(results))
    for path, text in outputs:
        target = Path(path)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")
        print(f"bench: wrote {target}", file=sys.stderr)


# --- running ----------------------------------------------------------------

def run_child(command):
    """Run a suite, passing termination signals on so it can clean up."""
    received = []
    child = None

    def forward(signum, _frame):
        # Forward once: a second signal could interrupt the child's cleanup.
        if not received:
            received.append(signum)
            if child is not None:
                child.send_signal(signum)

    signals = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)
    previous = {s: signal.signal(s, forward) for s in signals}
    try:
        # Own session, so a terminal Ctrl-C reaches the child only through us.
        child = subprocess.Popen(command, cwd=REPO_ROOT, start_new_session=True)
        if received:
            child.send_signal(received[0])
        status = child.wait()
    finally:
        for signum, handler in previous.items():
            signal.signal(signum, handler)
    if received:
        sys.exit(128 + received[0])
    return status


def run_suite(suite, out_dir, extra):
    out = out_dir / f"{suite}.json"
    out.unlink(missing_ok=True)  # never render a stale result
    script = SCRIPT_DIR / f"bench_{suite}.py"
    if not script.is_file():
        sys.exit(f"bench: error: {script} not found")
    print(f"bench: running {suite} suite -> {out}", file=sys.stderr)
    status = run_child([sys.executable, str(script), "--out", str(out), *extra])
    if status != 0:
        print(f"bench: error: {suite} suite failed (exit {status})", file=sys.stderr)
        sys.exit(status if status > 0 else 128 - status)
    if not out.is_file():
        sys.exit(f"bench: error: {suite} suite did not write {out}")
    return out


def parse_args(argv):
    parser = argparse.ArgumentParser(
        description="Run blood-droid benchmarks and render Markdown tables.")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--micro", action="store_true", help="run the host micro suite")
    mode.add_argument("--android", action="store_true", help="run the Android 13 suite")
    mode.add_argument("--all", action="store_true", help="run micro, then android")
    mode.add_argument("--signal", action="store_true",
                      help="run the head-to-head vs Waydroid (alternating pairs; includes micro)")
    parser.add_argument("--render", action="store_true", help="render JSON results")
    parser.add_argument("--out-dir", default=DEFAULT_OUT_DIR,
                        help="directory for suite JSON (default: %(default)s)")
    parser.add_argument("--trials", type=int, help="Android boot trials")
    parser.add_argument("--system-img", help="Android system.img")
    parser.add_argument("--vendor-img", help="Android vendor.img")
    parser.add_argument("--cpuset", 
                        help="CPU list for every suite run (--signal keeps its own micro pinning)")
    parser.add_argument("--micro-json", help="micro result to render")
    parser.add_argument("--android-json", help="Android result to render")
    parser.add_argument("--signal-json", help="head-to-head result to render")
    parser.add_argument("--out-doc", help="write the full report here")
    parser.add_argument("--out-readme-section", help="write the README summary here")
    args = parser.parse_args(argv)

    running = args.micro or args.android or args.all or args.signal
    if not running and not args.render:
        parser.error("choose --micro, --android, --all, --signal or --render")
    if running and (args.micro_json or args.android_json or args.signal_json):
        parser.error("--*-json only apply to --render on its own")
    if not running and not (args.micro_json or args.android_json or args.signal_json):
        parser.error("--render needs --micro-json, --android-json and/or --signal-json")
    android_only = (args.trials, args.system_img, args.vendor_img)
    if not (args.android or args.all or args.signal) and any(v is not None for v in android_only):
        parser.error("--trials/--system-img/--vendor-img need --android, --all or --signal")
    if not running and args.cpuset is not None:
        parser.error("--cpuset needs --micro, --android, --all or --signal")
    return args


def main(argv=None):
    args = parse_args(argv)
    inputs = []
    if args.micro or args.android or args.all or args.signal:
        out_dir = Path(args.out_dir).resolve()
        out_dir.mkdir(parents=True, exist_ok=True)
        cpuset = [] if args.cpuset is None else ["--cpuset", args.cpuset]
        if args.micro or args.all:
            inputs.append(("micro", run_suite("micro", out_dir, cpuset)))
        if args.android or args.all or args.signal:
            suite = "signal" if args.signal else "android"
            extra = list(cpuset)
            if args.trials is not None:
                extra += ["--trials", str(args.trials)]
            for flag, image in (("--system-img", args.system_img),
                                ("--vendor-img", args.vendor_img)):
                if image is not None:
                    extra += [flag, str(Path(image).resolve())]
            inputs.append((suite, run_suite(suite, out_dir, extra)))
        if not (args.render or args.out_doc or args.out_readme_section):
            return
    else:
        inputs = [(suite, path) for suite, path in
                  (("micro", args.micro_json), ("android", args.android_json),
                   ("signal", args.signal_json)) if path]
    try:
        render(inputs, args.out_doc, args.out_readme_section)
    except SchemaError as err:
        sys.exit(f"bench: error: {err}")
    except OSError as err:
        sys.exit(f"bench: error: cannot write output: {err}")


if __name__ == "__main__":
    main()
