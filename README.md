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
4. Tap **Save & reboot**. The setup AP is torn down and the device connects
   to your network, then to the MQTT broker and the bed over BLE.

That's it — the device connects to MQTT, publishes its state, and registers
itself with Home Assistant automatically (see **Home Assistant Integration**
below).

### Troubleshooting

- **Portal doesn't appear**: join `bedrest-setup-xxxxxx` manually and browse
  to <http://192.168.4.1/> directly. Some desktop browsers don't auto-popup.
- **Wrong WiFi password saved**: after 5 failed connect attempts the device
  automatically falls back to the setup portal again.
- **Re-run setup from scratch**: flashing alone keeps the stored config; to
  wipe it, run `esptool.py --chip esp32s3 --port /dev/ttyACM0 erase_flash`
  (or `make erase-flash` with the container tooling), then flash again.
- **Watch the logs**: `make monitor FLASH_DEVICE=/dev/ttyACM0` (or
  `screen /dev/ttyACM0 115200`) shows WiFi/MQTT/BLE connection state.

## Architecture

- **BLE**: Connects to one bed via NimBLE (ESP-IDF), subscribes for status
  notifications, sends commands via write-without-response.
- **MQTT**: Publishes retained per-attribute state, a combined status JSON,
  availability (with last will), and Home Assistant discovery configs; accepts
  commands on `bedrest/<label>/cmd` and reports results on
  `bedrest/<label>/cmd/response`. Motion commands latch with a watchdog and
  position-limit auto-stop for safety.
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

`make test` builds and runs the host-side unit tests for the protocol encoder
(`components/bedrest_protocol`) and the Home Assistant discovery generator
(`main/ha_discovery.c`) without any ESP-IDF tooling: command tables are
verified byte-for-byte against the original bedrest.js, argument
injection/checksums are property-tested across all in-range values, decimal
MQTT value conversion is covered, and every discovery entity type (number,
button, select, binary_sensor) is checked for valid JSON structure.

### CI

Gitea Actions (`.gitea/workflows/build.yaml`): unit tests → firmware build in
the ESP-IDF container → on `v*` tags, a release is created with all binaries
attached (including the merged single-file image).

## Project Layout

```
main/               Firmware entry point, MQTT/WiFi glue, BLE bed driver,
                    captive-portal provisioning + NVS config store
components/         bedrest_protocol: portable command encoder (testable off-target)
test/               Host-side unit tests for the protocol encoder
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
- **Binary sensor**: Bed Connectivity (driven by the availability topic).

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

### Manual MQTT (no discovery)

If you prefer YAML, the raw topics are documented under **MQTT Topics** above;
e.g. a slider is just an `mqtt.number` with `state_topic:
bedrest/<label>/state/head_pos` and a command template
`{"cmd":"headposition","value":{{ value_json.value }}}`.

## License

GPL-2.0-or-later (same as original bedrest).
