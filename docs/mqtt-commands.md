# MQTT Commands

Full reference for the command interface on `bedrest/<label>/cmd`.

## Message format

Commands are JSON objects with a `cmd` field:

```json
{"cmd":"flat"}
{"cmd":"headposition","value":50}
{"cmd":"headup","timeout_ms":3000}
```

- **Values are decimal integers.** `"value":50` means position 50. Hex is
  intentionally not accepted — it was a footgun in earlier APIs.
- Commands that need a value reject messages without one, and fixed commands
  reject messages with one, so typos fail loudly on `cmd/response`.
- Every command gets a reply on `bedrest/<label>/cmd/response`:
  `{"cmd":"flat","ok":true}` or `{"cmd":"headup","ok":false,"error":"..."}`.

## Fixed commands (no value)

| Command | Effect |
|---------|--------|
| `flat` | Lay the bed flat (head and foot to 0) |
| `zerog` | Zero-G preset position |
| `antisnore` | Anti-snore preset position |
| `headup` / `headdown` | Raise / lower head (latching — see below) |
| `footup` / `footdown` | Raise / lower foot (latching) |
| `massageheaddown` / `massageheadup` | Massage head intensity down / up (latching) |
| `massagefootdown` / `massagefootup` | Massage foot intensity down / up (latching) |
| `stopmotion` | Stop all motion |
| `stopmassage` | Stop massage (also cancels a running full-body program) |
| `stoptimer` | Cancel any active bed timer |
| `lighttoggle` | Toggle the under-bed light |
| `memsave1`–`memsave4` | Save current position to memory preset |
| `memrecall1`–`memrecall4` | Recall memory preset |
| `check_update` | Query for a newer firmware release (report only) |
| `install_update` | Download and install the newest release |

## Parameterized commands

| Command | Value range | Effect |
|---------|-------------|--------|
| `headposition` | 0–100 | Head angle percent of travel |
| `footposition` | 0–100 | Foot angle percent of travel |
| `headmassage` | 0–10 | Head massage intensity |
| `footmassage` | 0–10 | Foot massage intensity |
| `lightbrightness` | 0–124 | Under-bed light brightness |
| `lighttimer` | 0–65535 | Light auto-off timer (seconds) |
| `fullbodymassage` | 1–4 | Start one of four full-body massage programs |

### Full-body massage notes

`fullbodymassage` starts one of the bed's built-in wave programs (matching the
Reverie app's Service108 `massageToLevel(1..4)`). To cancel a running
program, send `stopmassage` — it zeroes both wave massage sliders. The bed has
no dedicated cancel frame and reports no "active program" state, so the
firmware cannot tell whether a program is running (e.g. started from the
physical remote); `stopmassage` unconditionally sends both zeroing frames.

## Motion latching and safety nets

Motion commands (`headup`, `headdown`, `footup`, `footdown`, massage jog)
**latch**: they start moving and stay moving until stopped. This mirrors
press-and-hold semantics for dashboards, where a single tap should begin
motion rather than complete instantly.

Two safety nets are always active:

1. **Watchdog** — motion force-stops after `timeout_ms` if given in the
   command, or after `CONFIG_BEDREST_MOTION_WATCHDOG_MS` (default 60 s)
   otherwise. A lost "stop" message can never leave the bed moving.
2. **End-of-travel auto-stop** — reaching the end of travel in the commanded
   direction stops the bed automatically.

For timed motion without latching, include a timeout:

```json
{"cmd":"headup","timeout_ms":3000}
```

## Examples

```json
{"cmd":"flat"}
{"cmd":"headposition","value":35}
{"cmd":"footposition","value":60}
{"cmd":"headmassage","value":7}
{"cmd":"fullbodymassage","value":2}
{"cmd":"memrecall1"}
{"cmd":"lightbrightness","value":80}
{"cmd":"check_update"}
{"cmd":"install_update"}
```

## State topics (read-only)

The device publishes retained state you can subscribe to:

| Topic | Payload |
|-------|---------|
| `state/head_pos` | 0–100 |
| `state/foot_pos` | 0–100 |
| `state/head_massage` | 0–10 |
| `state/foot_massage` | 0–10 |
| `status` | combined JSON snapshot: `{"head_pos":50,"foot_pos":80,"head_massage":0,"foot_massage":0}` |
| `availability` | `online` / `offline` (also set as the MQTT last will) |

Because everything is retained, a subscriber that connects after the device
has been running still gets the full current state immediately.