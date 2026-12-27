# Tear Verification

`blood-droid` ships a standalone **Tear v4** protocol host binary (`blood-droid-tear`) in [`pkg/tear_host/`](../pkg/tear_host/) for property-based state-machine verification with `@anomaly/tear@0.4.0`.

## Running

### Built-in Deterministic Self-Check

Runs `200` randomized trials of `48` steps each (`36` possible actions). The model drives the real `droid_runtime.Supervisor` over `droid_sys.Sys.Fake`:

```sh
./build/blood-droid-tear --self-check
# blood-droid-tear self-check PASS: 200 trials, 0 violations
```

Actions are drawn from the high 32 bits of a 64-bit LCG (the low bits cycle with a short period). A violating trial is shrunk to a minimal action trace. A run of 200 or more trials also fails if no trial crashed a `Frozen` container.

Running with no flags starts the Tear v4 protocol loop (supports `TEAR_CHANNEL_FDS`, `TEAR_CHANNEL_ADDR`, `TEAR_SOCKET` + `hello`, and `stdio` fallback).

### Planted-Bug Detection

Verify that invariants actually catch defects by injecting a named bug:

```sh
./build/blood-droid-tear --self-check --plant-bug freeze_input_leak
./build/blood-droid-tear --self-check --plant-bug perm_leak
```

(`--bug-name` is accepted as an alias for `--plant-bug`.)

### CI

The `Dockerfile` `prove` stage runs `blood-droid-tear --self-check`, requires the 200-trial pass line, then runs both planted bugs and requires each to exit `1` with `self-check FAIL`.

### Deterministic Replay with `@anomaly/tear@0.4.0`

Use `pkg/tear_host/prove.sh` or invoke Tear directly with `--replay --twice` to confirm deterministic counterexample reproduction and shrinking.

## Verified Invariants

[`DroidModel.check_invariants`](../pkg/tear_host/model.blood) runs after every action of a self-check trial, and after every `open` and `check` op of the Tear protocol. There are 12 invariant IDs:

| # | Invariant | Guarantee |
|---|---|---|
| 1 | `assert:frozen-zero-input` | No input, launch or force-stop is delivered while `Frozen`, `Stopped` or `Crashed`. |
| 2 | `assert:firewall-deny` | A denied permission never succeeds, and a denied clipboard is neither crossed over the bridge nor read. |
| 3 | `assert:clipboard-firewall-sync` | Revoking `clipboard` clears the host and guest buffers. |
| 4 | `assert:policy-sync` | The `Supervisor` policy matches the requested one; a connected guest matches it, and a disconnected guest is not reported as synced. |
| 5 | `assert:no-blank-active-frame` | A blank or uniform frame is never accepted as the active frame. |
| 6 | `assert:crash-clean-recovery` | A `Crashed` container keeps no surface or focus. |
| 7 | `assert:install-replace-idempotent` | Re-installing `com.folio.launcher` leaves one entry. |
| 8 | `assert:supervisor-pid` | A live container has a live pid; a stopped or crashed one has none. |
| 9 | `assert:cgroup-state` | The cgroup freezer matches `Frozen`. |
| 10 | `assert:crash-detected` | `poll_health` notices a killed container, including a frozen one. |
| 11 | `assert:crash-accounting` | `crash_count` equals the observed crashes. |
| 12 | `assert:freeze-thaw-accounting` | Thaws never exceed freezes, and unmatched freezes are the open one or ones ended by stop or crash. |

## Planted Bugs

| Bug Name | Injected Fault | Invariant Triggered |
|---|---|---|
| `freeze_input_leak` | Allows `tap_input` delivery while `Frozen`. | `assert:frozen-zero-input` |
| `perm_leak` | Lets a denied permission request succeed and `clipboard_exfil` cross the bridge. | `assert:firewall-deny` |

## Model Action Space (36 Actions)

- Lifecycle: `start`, `freeze`, `thaw`, `stop`, `crash_oom`, `poll_health` (crashes can hit a frozen container).
- Bridge: `bridge_disconnect`, `bridge_reconnect` (re-sends the policy), `policy_sync`.
- Apps and input: two installs, two launches, a force-stop, tap, swipe and text.
- Firewall: a request and a toggle for each of the 6 permissions, plus `set_strict` and `set_unrestricted`.
- Clipboard: `clipboard_set`, `clipboard_get`, `clipboard_exfil`; revoking `clipboard` must clear both buffers.
- Frames: `commit_frame`, `commit_blank_frame`.

The model starts unrestricted. The full list is `action_names` in [`model.blood`](../pkg/tear_host/model.blood).
