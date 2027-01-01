#!/usr/bin/env bash
set -euo pipefail

BLOOD="${BLOOD:-${HOME:-}/.blood/toolchains/v0.0.30/blood}"
if [ ! -x "$BLOOD" ]; then
    BLOOD="$(command -v blood || true)"
fi
if [ -z "$BLOOD" ]; then
    echo "error: Blood 0.0.30 not found: install it under ~/.blood/toolchains/v0.0.30, put blood on PATH, or set BLOOD=/path/to/blood" >&2
    exit 127
fi

if [ -z "${BLOOD_CC:-}" ]; then
    if [ -x "${HOME:-}/.local/opt/blood-env/clang" ]; then
        BLOOD_CC="${HOME:-}/.local/opt/blood-env/clang"
    elif [ -x /usr/lib/llvm-23/bin/clang ]; then
        BLOOD_CC=/usr/lib/llvm-23/bin/clang
    else
        BLOOD_CC="$(command -v clang || true)"
        if [ -z "$BLOOD_CC" ]; then
            echo "error: clang not found: install it or set BLOOD_CC=/path/to/clang" >&2
            exit 127
        fi
    fi
fi

export BLOOD_CC
exec "$BLOOD" "$@"
