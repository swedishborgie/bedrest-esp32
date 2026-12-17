# OTA Updates

The device can upgrade its own firmware over the network — no USB cable or
reflashing required after the initial install.

## How it works

1. The device queries the GitHub releases API for the newest release tag.
2. It compares that against its running version (stamped into the firmware
   image at build time).
3. If a newer release exists, it downloads `bedrest-esp32.bin` over HTTPS
   from the release assets, writes it to the inactive OTA partition, and
   validates it.
4. On reboot it boots the new image. If the new image fails to boot, the
   bootloader **rolls back automatically** to the previous working version.

There is no anti-rollback: pushing an older tag will not downgrade a device
that already runs a newer one (the version check only offers *newer* releases).

## Triggering an update

### From Home Assistant

The device publishes **Check for Update** and **Install Update** buttons
automatically. Press them from the device page, or build an automation around
the `state/firmware_version` and `state/latest_version` sensors.

### From MQTT

```json
{"cmd":"check_update"}
{"cmd":"install_update"}
```

Publish to `bedrest/<label>/cmd`. Results and errors appear on
`bedrest/<label>/cmd/response`; install progress streams to
`bedrest/<label>/state/ota_progress` (a percentage).

### Behavior notes

- `check_update` only *reports* — it never installs. Use `install_update` to
  actually download and flash.
- Both commands are rejected with an error on `cmd/response` if no update
  server URL is configured (see below).
- The OTA base URL is fixed in NVS at provisioning time; MQTT can only trigger
  check/install, never point the device at an arbitrary URL. This is a
  deliberate security boundary.

## Update server configuration

By default, updates are pulled from this project's GitHub repo:
`https://github.com/swedishborgie/bedrest-esp32`.

Version checks **always** query the GitHub API for this repo (the owner/repo
path is baked into the firmware). The configured URL only selects *where the
binaries are downloaded from* — so a self-hosted mirror works too, as long as
it serves release assets at the same GitHub-style paths:

```
<base>/releases/download/<tag>/bedrest-esp32.bin
```

To change or disable update checks, use the **Firmware update server URL**
field in the setup wizard or the always-on config UI (served on the device's
LAN address). Leaving it blank restores the default.

## Manual update (USB)

If OTA is unavailable or broken, you can always reflash over USB:

```sh
esptool.py --chip esp32s3 --port /dev/ttyACM0 write_flash 0x0 bedrest-esp32-merged.bin
```

This preserves NVS (WiFi/MQTT/bed config), so no re-provisioning is needed.
To wipe config too, run `erase_flash` first — or use
`make backup-flash` / `make restore-flash` to preserve it. See
[Development](development.md).

## Troubleshooting

- **"No update server configured"** — the OTA base URL was never set. Open
  the config UI and fill in the Firmware update server URL field (or leave it
  blank for the default).
- **Download fails / times out** — check that the device can reach
  `github.com` and `objects.githubusercontent.com` over HTTPS (DNS, firewall,
  proxy). The serial log (`make monitor`) shows the exact URL and TLS errors.
- **Device stuck in a boot loop after update** — this should not happen
  (bootloader rollback), but if it does, reflash via USB as above. If you see
  `App version: 1` in the logs, you have a firmware build with broken version
  stamping — use a release built from v0.5.3 or later.
- **Version check says "up to date" but you expected an update** — GitHub's
  API can lag a minute or two behind a fresh release; also confirm the running
  version (`state/firmware_version`) matches what you think is installed.