# BedREST ESP32

ESP32-S3 firmware for controlling Reverie MotionSIGNATURE smart bed bases,
ported from the original [bedrest](https://github.com/swedishborgie/bedrest)
Node.js service. One controller per bed; communicates with a home MQTT broker.

Target hardware: **Seeed XIAO ESP32S3** (ESP32-S3R8: 8MB flash, 8MB octal PSRAM).

## Getting Started

### 1. Get the firmware

Download **`bedrest-esp32-merged.bin`** from the
[releases page](https://git.michaelpowers.net/swedishborgie/bedrest-esp32/releases)
(this is a single image containing bootloader + partition table + app; the
individual component binaries are attached too if you prefer flashing them
separately).

### 2. Put the XIAO into DFU (bootloader) mode

The XIAO ESP32S3 has no UART bridge — everything goes over its USB-C port.

1. Unplug the XIAO (or press reset).
2. Hold the **BOOT** button, plug in USB-C (or press reset while holding BOOT).
   It should appear as a `cdc-xiaoa...` / DFU serial device (`/dev/ttyACM0`
   on Linux, `/dev/cu.usbmodem*` on macOS).

If the device is already running firmware you can also just double-press
reset to enter DFU.

### 3. Flash

**Option A — esptool directly (no ESP-IDF needed):**

```sh
pip install esptool   # or: python3 -m pip install esptool
esptool.py --chip esp32s3 --port /dev/ttyACM0 write_flash 0x0 bedrest-esp32-merged.bin
```

(On macOS/Linux you may need `--before usb_reset` if auto-reset doesn't kick in.)

**Option B — via the ESP-IDF container (if you have podman/docker):**

```sh
make flash FLASH_DEVICE=/dev/ttyACM0
```

### 4. Run the setup wizard

On first boot the device has no configuration, so it starts an open setup
access point:

1. Join the WiFi network **`bedrest-setup-xxxxxx`** (open, no password; the
   suffix comes from the device MAC).
2. Your phone/tablet should pop up a "sign in to network" prompt automatically
   (the device hijacks DNS). If not, browse to <http://192.168.4.1/>.
3. Fill in the form: WiFi network (scanned list or typed manually), WiFi
   password, MQTT broker URI/credentials, **bed MAC address** (printed on /
   documented with the bed controller), and a bed label (e.g. `alice`).
   Optionally set a **firmware update server URL** (+ read-only token for a
   private repo) to enable over-the-air updates — see **Firmware Updates**.
4. Tap **Save & reboot**. The setup AP is torn down and the device connects
   to your network, then to the MQTT broker and the bed over BLE.

That's it — the device connects to MQTT, publishes its state, and registers
itself with Home Assistant automatically (see **Home Assistant Integration**
below).

### Troubleshooting

- **Portal doesn't appear**: join `bedrest-setup-xxxxxx` manually and browse
  to <http://192.168.4.1/> directly. Some desktop browsers don't auto-popup.
- **Wrong WiFi password saved**: after 5 failed initial-connection attempts
  the device falls back to the setup portal. (Once it has connected at least
  once, a disconnect is treated as a transient AP outage and retried
  indefinitely instead.)
- **Re-run setup from scratch**: flashing alone keeps the stored config; to
  wipe it, run `esptool.py --chip esp32s3 --port /dev/ttyACM0 erase_flash`
  (or `make erase-flash` with the container tooling), then flash again.
- **Watch the logs**: `make monitor FLASH_DEVICE=/dev/ttyACM0` (or
  `screen /dev/ttyACM0 115200`) shows WiFi/MQTT/BLE connection state.
- **Reconfigure later without reflashing**: the same setup form is served on
  the device's LAN address(es) at all times, even after provisioning. Saves
  apply live (STA reconnect / MQTT restart); only a bed-MAC or label change
  triggers a reboot.

## Architecture

- **BLE**: Connects to one bed via NimBLE (ESP-IDF) as central. Status is
  streamed on the characteristic's advertised subscription style — this bed
  uses *indications*, and the firmware subscribes per advertised property so
  either works. Commands are sent write-with-response when the characteristic
  advertises WRITE, falling back to write-without-response.
- **MQTT**: Publishes retained per-attribute state, a combined status JSON,
  availability (with last will), and Home Assistant discovery configs; accepts
  commands on `bedrest/<label>/cmd` and reports results on
  `bedrest/<label>/cmd/response`. Motion commands latch with a watchdog and
  position-limit auto-stop for safety.
- **OTA**: Pulls release assets from a self-hosted Gitea over HTTPS (server
  URL + optional token configured via the portal, fixed in NVS — MQTT can
  only trigger check/install, never point at an arbitrary URL). Uses
  `esp_https_ota` with bootloader rollback on failed verification.
- **WiFi**: STA mode. Credentials are configured at runtime via a captive
  portal (see above) and stored in NVS — nothing sensitive is compiled in.

## MQTT Topics

All topics are rooted at `bedrest/<label>/` where `<label>` is the bed label
from the setup wizard. Everything published by the device is **retained**, so
Home Assistant (or any other subscriber) recovers full state after a restart
without waiting for the bed to move.

| Topic | Direction | Payload |
|-------|-----------|---------|
| `bedrest/<label>/cmd` | broker → ESP32 | `{"cmd":"flat"}` · `{"cmd":"headposition","value":50}` · `{"cmd":"headup","timeout_ms":3000}` |
| `bedrest/<label>/cmd/response` | ESP32 → broker | `{"cmd":"flat","ok":true}` or `{"cmd":"headup","ok":false,"error":"..."}` |
| `bedrest/<label>/state/head_pos` | ESP32 → broker | bare number 0–100 (retained) |
| `bedrest/<label>/state/foot_pos` | ESP32 → broker | bare number 0–100 (retained) |
| `bedrest/<label>/state/head_massage` | ESP32 → broker | bare number 0–10 (retained) |
| `bedrest/<label>/state/foot_massage` | ESP32 → broker | bare number 0–10 (retained) |
| `bedrest/<label>/status` | ESP32 → broker | combined JSON snapshot, e.g. `{"head_pos":50,"foot_pos":80,"head_massage":0,"foot_massage":0}` (retained) |
| `bedrest/<label>/state/firmware_version` | ESP32 → broker | running firmware version string (retained; republished on connect) |
| `bedrest/<label>/state/latest_version` | ESP32 → broker | newest release tag seen by the last update check (retained) |
| `bedrest/<label>/state/ota_progress` | ESP32 → broker | install progress percentage, published while updating (retained) |
| `bedrest/<label>/availability` | ESP32 → broker | `online` / `offline` (retained; also set as the MQTT last will) |

### Command semantics

- **Values are decimal integers** (`"value":50` means position 50). Hex is
  intentionally not accepted — it was a footgun in the original bedrest API.
- Commands that need a value reject messages without one, and fixed commands
  reject messages with one, so typos fail loudly on `cmd/response`.
- **Motion commands latch**: `headup`, `headdown`, `footup`, `footdown`,
  `massageheadup/down`, `massagefootup/down` start moving and stay moving
  until the matching stop (`stopmotion`, `stopmassage`).
  This mirrors press-and-hold semantics for dashboards.
- **Safety nets** (both active):
  - a per-command watchdog force-stops motion after `timeout_ms` if given, or
    after `CONFIG_BEDREST_MOTION_WATCHDOG_MS` (default 60 s) otherwise — so a
    lost release message can never leave the bed moving;
  - reaching the end of travel in the commanded direction auto-stops.

## Commands

All commands from the original bedrest are supported:

**Fixed**: `antisnore`, `flat`, `footdown`, `footup`, `headdown`, `headup`,
`memrecall1-4`, `memsave1-4`, `massagefootdown/up`, `massageheaddown/up`,
`stopmotion`, `stoptimer`, `lighttoggle`, `zerog`, `stopmassage`.

**Parameterized** (decimal `value`): `headposition` (0–100), `footposition`
(0–100), `headmassage` (0–10), `footmassage` (0–10), `lightbrightness`
(0–124), `lighttimer` (0–65535), `fullbodymassage` (0x41–0x44, i.e. 65–68;
starts one of the four full-body massage programs — wire bytes `55 41 14`
.. `55 44 11`, matching the Reverie app's Service108 `massageToLevel(1..4)`).

**Full-body massage cancel**: `stopmassage` also cancels a running full-body
program by zeroing both wave massage sliders (`headmassage`/`footmassage`
to 0). The bed has no dedicated cancel frame; `stopmotion`, `stoptimer` and
`stopmassage` itself were all verified ineffective on hardware. Both zeroing
frames are sent unconditionally on every `stopmassage` — the bed reports no
active program, so the firmware cannot tell whether one is running (e.g.
started from the physical remote or before a reboot).

The former massage-motion stop command was removed: it never stopped the
bed's massage motors on hardware.

**Update management**: `check_update` and `install_update` (no value) query
the configured Gitea server for a newer release and install it, respectively.
Both are rejected with an error on `cmd/response` when no update server URL
is configured; see **Firmware Updates** below.

## Development

### Building from source

Requires podman and the ESP-IDF container image. The Makefile wraps everything:

```sh
make test    # host-side protocol unit tests (no container needed)
make build   # full firmware build in espressif/idf:release-v5.3
make flash   # flash to connected ESP32-S3
make monitor # serial monitor
```

Or manually with `idf.py` inside the container:

```sh
podman run --rm -v $PWD:/workspace -w /workspace \
  docker.io/espressif/idf:release-v5.3 \
  bash -c ". \$IDF_PATH/export.sh && idf.py set-target esp32s3 && idf.py build"
```

### Testing

`make test` builds and runs the host-side unit tests without any ESP-IDF
tooling: command tables are verified byte-for-byte against the original
bedrest.js, argument injection/checksums are property-tested across all
in-range values, decimal MQTT value conversion is covered, every discovery
entity type (number, button, select, binary_sensor) is checked for valid JSON
structure, command-payload parsing (`command_parse.c`) and the OTA version
comparison (`version_compare.c`) have dedicated tests.

### CI

Gitea Actions (`.gitea/workflows/build.yaml`): unit tests → firmware build in
the ESP-IDF container → on `v*` tags, a release is created with all binaries
attached (including the merged single-file image).

## Project Layout

```
main/               Firmware entry point, WiFi glue, BLE bed driver,
                    MQTT service (mqtt_service + commands/ota/discovery
                    publish), motion latching/watchdog, captive-portal and
                    always-on config web UI
test/               Host-side unit tests (no ESP-IDF needed)
components/
  bedrest_protocol/ Portable command encoder + payload parser (host-testable)
  bedrest_config/   NVS-backed runtime config store
  ota_update/       Gitea release check + esp_https_ota install, pure
                    version comparison shared with the host tests
.gitea/workflows/   CI: test → build firmware → release on tag
```

## Home Assistant Integration

The device publishes **MQTT discovery** configs on connect, so no YAML is
needed: add your broker under Settings → Devices & Services → MQTT (if not
already), and the bed appears automatically as a device ("`<label>` Bed") with:

- **Number** entities: Head/Foot Position (0–100 sliders), Head/Foot Massage
  (0–10) — these are your dashboard sliders;
- **Buttons**: Flat, Zero-G, Anti Snore, Stop Timer, Light Toggle, memory
  presets (save/recall 1–4), and the motion jog buttons;
- **Select**: Full Body Massage preset;
- **Binary sensor**: Bed Connectivity (driven by the availability topic);
- **Text sensors**: Firmware Version, Latest Firmware and OTA Progress —
  these back the update workflow described under **Firmware Updates**.

Discovery configs are retained on `homeassistant/<component>/bedrest_<label>_<entity>/config`
and re-published on every connect, so they survive HA reinstalls. If you rename
entities in the HA UI, those overrides persist; wiping and re-adding the MQTT
integration restores the firmware defaults.

### Press-and-hold motion (optional)

Native Lovelace buttons fire on tap only. The motion commands latch until
stopped, so a true press-and-hold needs a small custom card: wire
`mousedown`/`touchstart` to e.g. `button.press` on *Head Up* and
`mouseup`/`touchend` to *Stop Motion*. Any Lovelace JS snippet or
browser_mod card can do this; the firmware side is already complete (and the
watchdog guarantees motion stops even if the release never arrives).

Alternatively, send `{"cmd":"headup","timeout_ms":3000}` from an automation or
script for "move for 3 seconds" behavior with native entities.

## Firmware Updates

Updates are pulled from a self-hosted Gitea over HTTPS; there is no public
update channel. Configure the server in the setup form (or via the always-on
config UI) with:

- **Firmware update server URL**: the Gitea *server root* only, e.g.
  `https://git.example.net` — the owner/repo path is baked into the firmware;
- **Firmware update token** (optional): a read-only PAT if the repository is
  private. It is stored unencrypted in NVS alongside the MQTT credentials.

Leave the URL empty to disable update checks entirely.

Then either press **Check for Update** / **Install Update** in Home Assistant
(the buttons are always published, even when OTA is disabled — they reply with
an error on `cmd/response`), or send the commands over MQTT:

```json
{"cmd":"check_update"}
{"cmd":"install_update"}
```

`install_update` downloads the newest release's `bedrest-esp32.bin`, validates
it, reboots into it, and the bootloader rolls back automatically if the new
image fails to boot. Install progress appears on
`bedrest/<label>/state/ota_progress`. There is no anti-rollback: pushing an
older tag will not downgrade a device that already runs a newer one.

### Manual MQTT (no discovery)

If you prefer YAML, the raw topics are documented under **MQTT Topics** above;
e.g. a slider is just an `mqtt.number` with `state_topic:
bedrest/<label>/state/head_pos` and a command template
`{"cmd":"headposition","value":{{ value_json.value }}}`.

## License

GPL-2.0-or-later (same as original bedrest).
