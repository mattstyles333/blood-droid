#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$ROOT/build/blood-droid-tear"
mkdir -p "$ROOT/build"

echo "[1/5] Building blood-droid-tear..."
"$ROOT/tools/blood.sh" build droid_tear.main -o "$OUT"

echo "[2/5] Running --self-check (200 seeded chaos trials, clean)..."
"$OUT" --self-check

echo "[3/5] Verifying planted bug detection (freeze_input_leak)..."
if "$OUT" --self-check --bug-name freeze_input_leak; then
    echo "ERROR: freeze_input_leak planted bug was NOT caught!" >&2
    exit 1
else
    echo "OK: freeze_input_leak planted bug caught as expected."
fi

echo "[4/5] Verifying planted bug detection (perm_leak)..."
if "$OUT" --self-check --bug-name perm_leak; then
    echo "ERROR: perm_leak planted bug was NOT caught!" >&2
    exit 1
else
    echo "OK: perm_leak planted bug caught as expected."
fi

# TEAR_BIN overrides; otherwise a repo-local install, `tear` on PATH, then an offline `npx`.
TEAR=()
if [[ -n "${TEAR_BIN:-}" ]]; then
    TEAR=("$TEAR_BIN")
elif [[ -x "$ROOT/build/tear-cli/node_modules/.bin/tear" ]]; then
    TEAR=("$ROOT/build/tear-cli/node_modules/.bin/tear")
elif command -v tear >/dev/null 2>&1; then
    TEAR=("$(command -v tear)")
elif command -v npx >/dev/null 2>&1 && npx --no-install @anomaly/tear@0.4.0 --version >/dev/null 2>&1; then
    TEAR=(npx --no-install @anomaly/tear@0.4.0)
fi

if [[ ${#TEAR[@]} -gt 0 ]]; then
    echo "[5/5] Running Tear CLI (${TEAR[*]})..."
    "${TEAR[@]}" test --host "$OUT" --runs 200 --seed 1
    set +e
    BUG_OUT="$("${TEAR[@]}" test --host "$OUT" --bug-name freeze_input_leak 2>&1)"
    BUG_RC=$?
    set -e
    echo "$BUG_OUT"
    if [[ "$BUG_RC" -eq 0 ]]; then
        echo "ERROR: Tear CLI did NOT catch freeze_input_leak planted bug!" >&2
        exit 1
    fi
    TOKEN="$(printf '%s\n' "$BUG_OUT" | grep -oE 'tpbt1_[A-Za-z0-9_-]+' | head -n1 || true)"
    if [[ -n "$TOKEN" ]]; then
        echo "Replaying token $TOKEN twice..."
        set +e
        "${TEAR[@]}" test --host "$OUT" --bug-name freeze_input_leak --replay "$TOKEN" --twice
        REP_RC=$?
        set -e
        if [[ "$REP_RC" -eq 0 ]]; then
            echo "ERROR: Tear replay did NOT reproduce freeze_input_leak!" >&2
            exit 1
        fi
        echo "OK: deterministic replay confirmed."
    fi
else
    echo "[5/5] Note: @anomaly/tear@0.4.0 CLI not installed yet; TEAR_CHANNEL_FDS/ADDR/SOCKET host ready at $OUT."
fi
