# BedREST ESP32

Control a **Reverie MotionSIGNATURE** smart bed from your home network — no
cloud, no Reverie app required. A small ESP32-S3 board connects to the bed
over Bluetooth LE and exposes it to **MQTT** and **Home Assistant**, so you
can automate, schedule, or voice-control your bed with whatever you already
run at home.

- **No cloud dependency** — everything stays on your LAN.
- **Home Assistant native** — the bed appears automatically as a device with
  sliders, buttons, and update sensors. No YAML needed.
- **Over-the-air updates** — upgrade from any device on your network via
  MQTT or Home Assistant; no re-flashing required.

Target hardware: **Seeed XIAO ESP32-S3** (ESP32-S3R8: 8 MB flash, 8 MB
octal PSRAM) — a ~$14 board available from Seeed and other resellers. Any
ESP32-S3 with BLE and ≥8 MB flash works.

## What you need

- A Reverie MotionSIGNATURE bed base (or compatible Reverie-protocol bed)
- A Seeed XIAO ESP32-S3 board
- A USB-C cable
- Access to a home MQTT broker (e.g. [Mosquitto](https://mosquitto.org/),
  Eclipse Mosquitto add-on in Home Assistant, etc.)
- Optionally: Home Assistant with the MQTT integration enabled

## Installation

### 1. Download the firmware

Grab **`bedrest-esp32-merged.bin`** from the
[latest release](https://github.com/swedishborgie/bedrest-esp32/releases/latest).
This single file contains everything (bootloader + partition table + app).

### 2. Put the XIAO into flashing mode

The XIAO ESP32-S3 has no UART bridge — everything goes over its USB-C port.

1. Unplug the XIAO.
2. Hold the **BOOT** button while plugging in USB-C (or press reset while
   holding BOOT). It appears as a serial device: `/dev/ttyACM0` on Linux,
   `/dev/cu.usbmodem*` on macOS, a COM port on Windows.

> If the board is already running firmware, double-press reset to enter
> flashing mode instead.

### 3. Flash the firmware

**Option A — esptool (simplest, no ESP-IDF needed):**

```sh
pip install esptool
esptool.py --chip esp32s3 --port /dev/ttyACM0 write_flash 0x0 bedrest-esp32-merged.bin
```

**Option B — make with podman/docker:**

```sh
make flash FLASH_DEVICE=/dev/ttyACM0
```

### 4. Run the setup wizard

On first boot the device starts an open WiFi access point:

1. Join **`bedrest-setup-xxxxxx`** (open, no password; suffix = device MAC).
2. A "sign in to network" prompt should appear automatically. If not, browse
   to <http://192.168.4.1/>.
3. Fill in:
   - **WiFi** — your home network (pick from the scanned list or type it)
   - **MQTT broker** — URI and credentials for your broker
   - **Bed MAC** — printed on / documented with your bed's controller
   - **Label** — a name for this bed (e.g. `lisa`)
4. Tap **Save & reboot**.

The device connects to WiFi, then MQTT, then the bed over BLE. You're done —
state starts flowing and Home Assistant discovery fires automatically.

> **Tip:** The setup form is also served on the device's LAN address at all
> times, so you can reconfigure later without reflashing. See
> [Configuration](docs/configuration.md).

## Home Assistant Integration

The device publishes **MQTT discovery** configs on connect — no YAML needed.
Add your broker under *Settings → Devices & Services → MQTT* (if not already
present) and the bed appears automatically as a device with:

| Entity type | What you get |
|-------------|--------------|
| **Number** sliders | Head/Foot Position (0–100), Head/Foot Massage (0–10) |
| **Buttons** | Flat, Zero-G, Anti Snore, Stop Timer, Light Toggle, memory presets 1–4, motion jog buttons |
| **Select** | Full Body Massage preset (programs 1–4) |
| **Binary sensor** | Bed Connectivity (online/offline) |
| **Text sensors** | Firmware Version, Latest Version, OTA Progress |

Discovery configs are retained and re-published on every connect, so they
survive Home Assistant reinstalls. Renamed entities in the HA UI keep their
overrides; wiping and re-adding the MQTT integration restores defaults.

For dashboards, automations, and press-and-hold motion tricks, see
[Home Assistant Integration](docs/home-assistant.md).

## Over-the-Air Updates

Once the device is running, you can upgrade it over the network — no USB
cable needed:

1. In Home Assistant, press the **Check for Update** or **Install Update**
   button (both are published automatically), or send an MQTT command:
   ```json
   {"cmd":"check_update"}
   {"cmd":"install_update"}
   ```
2. The device downloads the newest release from GitHub, validates it, and
   reboots into it. If the new image fails to boot, the bootloader rolls back
   automatically.

Updates are pulled from this project's GitHub releases by default. You can
point at a self-hosted mirror via the **Firmware update server URL** field in
the setup/config form. See [OTA Updates](docs/ota-updates.md) for details.

## MQTT Reference

All topics are rooted at `bedrest/<label>/` where `<label>` is the bed label
from the setup wizard. Everything published is **retained**, so subscribers
recover full state after a restart without waiting for the bed to move.

| Topic | Direction | Payload |
|-------|-----------|---------|
| `cmd` | broker → device | `{"cmd":"flat"}`, `{"cmd":"headposition","value":50}`, … |
| `cmd/response` | device → broker | `{"cmd":"flat","ok":true}` or error JSON |
| `state/head_pos` | device → broker | 0–100 (retained) |
| `state/foot_pos` | device → broker | 0–100 (retained) |
| `state/head_massage` | device → broker | 0–10 (retained) |
| `state/foot_massage` | device → broker | 0–10 (retained) |
| `status` | device → broker | combined JSON snapshot (retained) |
| `state/firmware_version` | device → broker | running version string (retained) |
| `state/latest_version` | device → broker | newest release seen (retained) |
| `state/ota_progress` | device → broker | install progress % (retained) |
| `availability` | device → broker | `online` / `offline` (retained + last will) |

### Supported commands

**Fixed (no value):** `antisnore`, `flat`, `footdown`, `footup`, `headdown`,
`headup`, `memrecall1`–`4`, `memsave1`–`4`, `massagefootdown/up`,
`massageheaddown/up`, `stopmotion`, `stoptimer`, `lighttoggle`, `zerog`,
`stopmassage`

**Parameterized (decimal `value`):** `headposition` (0–100), `footposition`
(0–100), `headmassage` (0–10), `footmassage` (0–10), `lightbrightness`
(0–124), `lighttimer` (0–65535), `fullbodymassage` (1–4)

**Update management:** `check_update`, `install_update` (no value)

Motion commands (`headup`, `headdown`, `footup`, `footdown`, massage jog,
etc.) **latch**: they start moving and stay moving until the matching stop
command or a watchdog timeout (default 60 s). This is intentional — it mirrors
press-and-hold semantics for dashboards. See
[MQTT Commands](docs/mqtt-commands.md) for full semantics and safety nets.

## Documentation

| Guide | Contents |
|-------|----------|
| [Configuration](docs/configuration.md) | Setup wizard fields, reconfiguring later, NVS reset |
| [Home Assistant](docs/home-assistant.md) | Discovery details, dashboard examples, press-and-hold motion |
| [OTA Updates](docs/ota-updates.md) | Update flow, self-hosted mirrors, troubleshooting |
| [MQTT Commands](docs/mqtt-commands.md) | Full command reference, safety nets, examples |
| [Development](docs/development.md) | Building from source, testing, CI, project layout |

## Troubleshooting

- **Portal doesn't appear** — join `bedrest-setup-xxxxxx` manually and browse
  to <http://192.168.4.1/> directly.
- **Wrong WiFi password saved** — after 5 failed attempts the device falls
  back to the setup portal automatically.
- **Re-run setup from scratch** — erase NVS with
  `esptool.py --chip esp32s3 --port /dev/ttyACM0 erase_flash`, then flash
  again. (Or use `make backup-flash` / `make restore-flash` to preserve your
  config — see [Development](docs/development.md).)
- **Watch the logs** — `make monitor FLASH_DEVICE=/dev/ttyACM0` shows
  WiFi/MQTT/BLE connection state in real time.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).