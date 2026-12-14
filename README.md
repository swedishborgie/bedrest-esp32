# BedREST ESP32

ESP32-S3 firmware for controlling Reverie MotionSIGNATURE smart bed bases,
ported from the original [bedrest](https://github.com/swedishborgie/bedrest)
Node.js service. One controller per bed; communicates with a home MQTT broker.

Target hardware: **Seeed XIAO ESP32S3** (ESP32-S3R8: 8MB flash, 8MB octal PSRAM).
Note the XIAO has no UART bridge — flash/monitor over its USB-C port
(`make flash FLASH_DEVICE=/dev/ttyACM0`; hold BOOT + plug in / double-press
BOOT to enter DFU if needed).

## Architecture

- **BLE**: Connects to one bed via NimBLE (ESP-IDF), subscribes for status
  notifications, sends commands via write-without-response.
- **MQTT**: Publishes bed status to `bedrest/<label>/status` and accepts
  commands on `bedrest/<label>/cmd`. Responds on
  `bedrest/<label>/cmd/response`.
- **WiFi**: STA mode. Credentials are configured at runtime via a captive
  portal (see below) and stored in NVS — nothing sensitive is compiled in.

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

## Setup (captive portal)

On first boot — or after `make erase-flash` — the device has no stored
configuration, so it starts an open setup access point:

1. Join the WiFi network **`bedrest-setup-xxxxxx`** (open, no password;
   the suffix comes from the device MAC).
2. Your phone/tablet should pop up a "sign in to network" prompt
   automatically (the device hijacks DNS). If not, browse to
   <http://192.168.4.1/>.
3. Fill in the form: WiFi network (scanned list or manual), WiFi password,
   MQTT broker URI/credentials, bed MAC address, and bed label.
4. Tap **Save & reboot**. The setup AP is torn down and the device connects
   to your network, then to the MQTT broker and the bed over BLE.

If the saved WiFi credentials turn out to be wrong (5 failed connect
attempts), the device falls back to the setup portal again automatically.

To re-run setup later: `make erase-flash` (or flash fresh firmware).

## Building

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

## Configuration

Set via `make menuconfig` (BedREST Configuration menu) or by editing
`sdkconfig.defaults`. Required settings:

- `BEDREST_BED_LABEL`: identifier for this bed (e.g. `alice`, `bob`)
- `BEDREST_BED_MAC`: MAC address of the bed controller
- `BEDREST_WIFI_SSID` / `BEDREST_WIFI_PASSWORD`
- `BEDREST_MQTT_URI`: e.g. `mqtt://mqtt.go.lan:1883`

## Project Layout

```
main/               Firmware entry point, MQTT/WiFi glue, BLE bed driver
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