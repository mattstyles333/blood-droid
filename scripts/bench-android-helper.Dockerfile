# Helper image for scripts/bench_android.py. Everything the benchmarked container
# needs is installed here, at image build time, so no apt-get runs during a timing.
FROM ubuntu:24.04

RUN apt-get update -qq \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
        squashfs-tools e2fsprogs iproute2 util-linux procps file >/dev/null \
    && rm -rf /var/lib/apt/lists/*
