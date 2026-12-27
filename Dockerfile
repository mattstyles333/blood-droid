# Built from the repository root. x86-64 only.
FROM ubuntu:24.04 AS toolchain

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        curl \
        git \
        clang \
        lld \
        pkg-config \
        libwayland-dev \
        wayland-protocols \
        squashfs-tools \
        e2fsprogs \
        xz-utils \
        binutils \
    && rm -rf /var/lib/apt/lists/*

# Blood 0.0.25, verified against the official release SHA256SUMS.txt.
ARG BLOOD_VERSION=0.0.25
ARG BLOOD_SHA256=0c5e90877eda2a174500dbe02f37b35b0c5e771a7e60919b3eb42cb517fd7e84
RUN curl -fsSL -o /tmp/blood.tar.gz \
        "https://github.com/anomalyco/blood/releases/download/v${BLOOD_VERSION}/blood-${BLOOD_VERSION}-linux-x86_64.tar.gz" \
    && echo "${BLOOD_SHA256}  /tmp/blood.tar.gz" | sha256sum -c - \
    && mkdir -p /opt/blood \
    && tar -xzf /tmp/blood.tar.gz -C /opt/blood \
    && rm /tmp/blood.tar.gz

# Zig 0.13.0 (static musl cross-compiler for the Android bridge), checksum from
# https://ziglang.org/download/index.json.
ARG ZIG_VERSION=0.13.0
ARG ZIG_SHA256=d45312e61ebcc48032b77bc4cf7fd6915c11fa16e4aad116b66c9468211230ea
RUN curl -fsSL -o /tmp/zig.tar.xz \
        "https://ziglang.org/download/${ZIG_VERSION}/zig-linux-x86_64-${ZIG_VERSION}.tar.xz" \
    && echo "${ZIG_SHA256}  /tmp/zig.tar.xz" | sha256sum -c - \
    && mkdir -p /opt/zig \
    && tar -xJf /tmp/zig.tar.xz -C /opt/zig --strip-components=1 \
    && rm /tmp/zig.tar.xz

ENV PATH=/opt/blood:/opt/zig:$PATH
ENV BLOOD_CC=clang

WORKDIR /src

# Copy workspace sources, fetch dependencies, check, and enforce 0-finding lint.
FROM toolchain AS check
COPY . .
RUN blood pkg fetch && blood check . && blood lint .
# bash -n takes one script per call: extra arguments are not parsed.
RUN set -eu; for f in scripts/*.sh tools/blood.sh examples/demo-apk/build.sh; do bash -n "$f"; done

# Build blood-droid CLI, Tear v4 host, bridge daemon, and the Wayland test clients.
FROM check AS build
RUN mkdir -p /out \
    && blood build --opt 3 --lto full droid_cli.main -o /out/blood-droid \
    && blood build droid_tear.main -o /out/blood-droid-tear \
    && CC=clang bash bridge/build.sh --require-android \
    && cp bridge/build/blood-droid-bridge-linux-x86_64 /out/blood-droid-bridge \
    && cp bridge/build/blood-droid-bridge-android-x86_64 bridge/build/blood-droid-bridge-android-arm64 /out/ \
    && for arch in x86_64 arm64; do \
         headers="$(readelf -l "/out/blood-droid-bridge-android-$arch")" || exit 1; \
         if echo "$headers" | grep -q INTERP; then echo "$arch bridge is not static" >&2; exit 1; fi; \
       done \
    && readelf -h /out/blood-droid-bridge-android-x86_64 | grep -q X86-64 \
    && readelf -h /out/blood-droid-bridge-android-arm64 | grep -q AArch64 \
    && (if [ -f tests/wayland_interop_client.c ]; then clang -Wall -Wextra -Werror -O2 tests/wayland_interop_client.c $(pkg-config --cflags --libs wayland-client) -o /out/wayland_interop_client; fi) \
    && clang -Wall -Wextra -Werror -O2 tests/wayland_bench_client.c -o /out/wayland_bench_client

# Prove: run live multi-process, libwayland-client, bridge, tear, and script proofs.
FROM build AS prove
RUN set -eu; \
    wait_ready() { \
      dir="$1"; want="$2"; shift 2; i=0; \
      while [ "$i" -lt 100 ]; do \
        for pid in "$@"; do \
          if ! kill -0 "$pid" 2>/dev/null; then echo "process $pid exited before ready" >&2; cat "$dir"/*.log >&2; return 1; fi; \
        done; \
        if [ -S "$dir/ctrl.sock" ] && [ -S "$dir/wayland-0" ] && [ -S "$dir/bridge.sock" ] \
          && out="$(/out/blood-droid status --run-dir "$dir" 2>/dev/null)" \
          && echo "$out" | grep -q "$want"; then return 0; fi; \
        i=$((i + 1)); sleep 0.1; \
      done; \
      echo "timed out waiting for $want in $dir" >&2; cat "$dir"/*.log >&2; return 1; \
    }; \
    /out/blood-droid --version | grep -q '^blood-droid '; \
    /out/blood-droid check-host; \
    args_dir="$(mktemp -d)"; cd "$args_dir"; \
    timeout 10 /out/blood-droid up --run-dir -h; \
    rc=0; timeout 10 /out/blood-droid up --width abc --demo --run-dir "$args_dir/run" || rc=$?; \
    if [ "$rc" -ne 1 ]; then echo "up --width abc exited $rc, want 1" >&2; exit 1; fi; \
    if [ -n "$(ls -A)" ]; then echo "rejected up left files behind: $(ls -A)" >&2; exit 1; fi; \
    cd /src; rmdir "$args_dir"; \
    rm -rf /tmp/proof; \
    BLOOD_DROID_BIN=/out/blood-droid /out/blood-droid proof-suite /tmp/proof; \
    test -s /tmp/proof/01_initial.png; \
    test -s /tmp/proof/02_after_input.png; \
    rm -rf /tmp/wl-interop && mkdir -p /tmp/wl-interop; \
    /out/blood-droid up --demo --run-dir /tmp/wl-interop --width 412 --height 915 --firewall strict >/tmp/wl-interop/daemon.log 2>&1 & \
    wl_pid=$!; \
    wait_ready /tmp/wl-interop state= "$wl_pid"; \
    XDG_RUNTIME_DIR=/tmp/wl-interop WAYLAND_DISPLAY=wayland-0 /out/wayland_interop_client | grep -q LIBWAYLAND_INTEROP_PASS; \
    json="$(/out/blood-droid status --json --run-dir /tmp/wl-interop)"; echo "$json"; \
    for want in '"state":"Running"' '"surfaces":' '"frames":[1-9]' '"restarts":'; do \
      echo "$json" | grep -q "$want"; \
    done; \
    /out/blood-droid down --run-dir /tmp/wl-interop; \
    wait "$wl_pid"; \
    rm -rf /tmp/br-interop && mkdir -p /tmp/br-interop; \
    /out/blood-droid up --demo --run-dir /tmp/br-interop >/tmp/br-interop/daemon.log 2>&1 & \
    br_pid=$!; \
    wait_ready /tmp/br-interop state= "$br_pid"; \
    /out/blood-droid-bridge --socket /tmp/br-interop/bridge.sock --test-mode >/tmp/br-interop/bridge.log 2>&1 & \
    bc_pid=$!; \
    wait_ready /tmp/br-interop bridge=true "$br_pid" "$bc_pid"; \
    /out/blood-droid status --run-dir /tmp/br-interop | tee /tmp/br-interop/status.txt; \
    grep -q 'bridge=true' /tmp/br-interop/status.txt; \
    /out/blood-droid logcat 5 --run-dir /tmp/br-interop | tee /tmp/br-interop/logcat.txt; \
    grep -q 'test-mode logcat lines=5' /tmp/br-interop/logcat.txt; \
    /out/blood-droid down --run-dir /tmp/br-interop; \
    kill -TERM "$bc_pid" 2>/dev/null || true; \
    wait "$bc_pid" || true; \
    wait "$br_pid"; \
    tear="$(/out/blood-droid-tear --self-check)"; echo "$tear"; \
    echo "$tear" | grep -q 'self-check PASS: 200 trials, 0 violations'; \
    for bug in freeze_input_leak perm_leak; do \
      rc=0; tear="$(/out/blood-droid-tear --self-check --plant-bug "$bug")" || rc=$?; echo "$bug: rc=$rc $tear"; \
      if [ "$rc" -ne 1 ]; then echo "planted bug $bug was not caught" >&2; exit 1; fi; \
      echo "$tear" | grep -q 'self-check FAIL'; \
    done; \
    bash tests/test_strip_aosp.sh; \
    rm -rf /tmp/stage /tmp/release && mkdir -p /tmp/release; \
    bash bridge/build.sh --stage /tmp/stage /out; \
    tar -C /tmp/stage -czf /tmp/release.tar.gz .; \
    tar -C /tmp/release -xzf /tmp/release.tar.gz; \
    bash tests/test_strip_aosp.sh /tmp/release
