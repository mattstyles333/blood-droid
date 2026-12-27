# Isolated Waydroid + LXC runtime for scripts/bench_waydroid.py.
# Everything installs into this image; the host is never touched.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
 && apt-get install -y --no-install-recommends ca-certificates curl gnupg \
 && curl -fsSL https://repo.waydro.id/waydroid.gpg -o /usr/share/keyrings/waydroid.gpg \
 && echo "deb [signed-by=/usr/share/keyrings/waydroid.gpg] https://repo.waydro.id/ noble main" \
      > /etc/apt/sources.list.d/waydroid.list \
 && apt-get update \
 && apt-get install -y --no-install-recommends \
      waydroid lxc lxc-utils dbus weston dnsmasq-base iptables nftables iproute2 kmod \
      python3 python3-gbinder python3-gi procps e2fsprogs squashfs-tools adb wl-clipboard grim \
 && rm -rf /var/lib/apt/lists/*

# Two Docker-only shims for waydroid-net.sh inside a private network namespace:
# drop iptables-legacy (needs host modules that are not loaded) so it uses the
# nft backend, and skip its CHECKSUM rule (xt_CHECKSUM is not loaded and this
# script never runs modprobe). CHECKSUM only fixes up DHCP replies.
RUN rm -f /usr/sbin/iptables-legacy /usr/sbin/ip6tables-legacy \
 && printf '#!/bin/sh\ncase " $* " in *" CHECKSUM "*) exit 0;; esac\nexec /usr/sbin/iptables-nft "$@"\n' \
      > /usr/local/sbin/iptables \
 && chmod 0755 /usr/local/sbin/iptables
