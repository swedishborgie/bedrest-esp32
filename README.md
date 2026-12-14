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

That's it — status now flows to `bedrest/<label>/status` and commands are
accepted on `bedrest/<label>/cmd`.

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
- **MQTT**: Publishes bed status to `bedrest/<label>/status` and accepts
  commands on `bedrest/<label>/cmd`. Responds on
  `bedrest/<label>/cmd/response`.
- **WiFi**: STA mode. Credentials are configured at runtime via a captive
  portal (see above) and stored in NVS — nothing sensitive is compiled in.

## MQTT Topics

| Topic                          | Direction   | Payload                                        |
|--------------------------------|-------------|------------------------------------------------|
| `bedrest/<label>/status`       | ESP32 → broker | `{"head_pos":50,"foot_pos":80,"head_massage":0,"foot_massage":0}` |
| `bedrest/<label>/cmd`          | broker → ESP32 | `{"cmd":"headup"}` or `{"cmd":"headposition","arg":"32"}` |
| `bedrest/<label>/cmd/response` | ESP32 → broker | `{"cmd":"headup","success":true}` |

## Commands

All commands from the original bedrest are supported:

**Fixed**: `antisnore`, `flat`, `footdown`, `footup`, `headdown`, `headup`,
`memrecall1-4`, `memsave1-4`, `massagefootdown/up`, `massageheaddown/up`,
`stopmotion`, `stoptimer`, `lighttoggle`, `zerog`, `stopmassage`,
`stopmassagemotion`.

**Parameterized** (hex argument): `headposition` (0–64), `footposition`
(0–64), `headmassage` (0–A), `footmassage` (0–A), `lightbrightness` (0–7C),
`lighttimer` (0–FFFF), `fullbodymassage` (41–44).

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
(`components/bedrest_protocol`) without any ESP-IDF tooling: command tables
are verified byte-for-byte against the original bedrest.js, argument
injection/checksums are property-tested across all in-range values, and the
MQTT hex-argument conversion is covered.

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

Use MQTT sensors/switches, e.g.:

```yaml
mqtt:
  sensor:
    - name: "Alice Bed Head"
      state_topic: "bedrest/alice/status"
      value_template: "{{ value_json.head_pos }}"
  switch:
    - name: "Alice Flat"
      command_topic: "bedrest/alice/cmd"
      payload_on: '{"cmd":"flat"}'
```

## License

GPL-2.0-or-later (same as original bedrest).
