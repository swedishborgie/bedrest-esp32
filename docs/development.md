# Development

Guide for building, testing, and contributing to the firmware.

## Prerequisites

- [podman](https://podman.io/) or docker (the Makefile uses podman; swap in
  `docker` if you prefer)
- The ESP-IDF container image is pulled automatically:
  `docker.io/espressif/idf:release-v5.3`
- For flashing/monitoring: access to the XIAO's USB serial device
  (`/dev/ttyACM0` on Linux). On Linux you may need your user in the
  `dialout` group, plus `--group-add keep-groups` when running containers
  (the Makefile handles this).

## Make targets

| Target | What it does |
|--------|--------------|
| `make test` | Host-side protocol unit tests (no ESP-IDF needed) |
| `make build` | Full firmware build in the ESP-IDF container |
| `make flash FLASH_DEVICE=/dev/ttyACM0` | Flash to a connected device |
| `make monitor FLASH_DEVICE=/dev/ttyACM0` | Serial monitor |
| `make erase-flash` | Wipe flash (resets NVS config) |
| `make backup-flash` | Dump full 8 MB flash image to `backups/` |
| `make restore-flash` | Restore a flash backup (default: newest in `backups/`) |
| `make menuconfig` | Open ESP-IDF configuration UI |
| `make clean` | Remove build artifacts |

## Building from source manually

If you'd rather use `idf.py` directly:

```sh
podman run --rm -v $PWD:/workspace -w /workspace \
  docker.io/espressif/idf:release-v5.3 \
  bash -c ". \$IDF_PATH/export.sh && idf.py set-target esp32s3 && idf.py build"
```

The firmware version is stamped from `git describe --tags` at build time (see
`CMakeLists.txt`). Tagged builds (`v*`) carry the release version; untagged
builds fall back to a dev/CI sentinel. **Important for OTA:** the version must
be stamped into the app image header, or devices will mis-compare versions —
CI passes the tag-derived version via the `BEDREST_VERSION` build arg (see
`Dockerfile.ci` and `.github/workflows/build.yaml`).

## Testing

`make test` builds and runs host-side unit tests without any ESP-IDF
tooling. Coverage includes:

- Command tables verified byte-for-byte against the reference protocol
- Argument injection / checksum property tests across all in-range values
- Decimal MQTT value conversion
- Every Home Assistant discovery entity type (number, button, select,
  binary_sensor) checked for valid JSON structure
- Command-payload parsing (`command_parse.c`)
- OTA version comparison (`version_compare.c`)

The green signal is `All protocol tests passed.`

## CI

GitHub Actions (`.github/workflows/build.yaml`):

1. **test** — runs `make test`
2. **build-firmware** — builds the firmware in the ESP-IDF container, merges
   all images into a single flashable file, and (on `v*` tags) creates a
   GitHub release with all binaries attached:
   - `bedrest-esp32-merged.bin` (single-file image, flash at 0x0)
   - `bedrest-esp32.bin` (app only — what OTA downloads)
   - `bootloader.bin`, `partition-table.bin`, `ota_data_initial.bin`

Releases are created with the built-in `GITHUB_TOKEN` (no repo secret needed,
since the repo is public). Release assets upload to `uploads.github.com`.

## Project layout

```
main/               Firmware entry point, WiFi glue, BLE bed driver,
                    MQTT service (mqtt_service + commands/ota/discovery
                    publish), motion latching/watchdog, captive-portal and
                    always-on config web UI
test/               Host-side unit tests (no ESP-IDF needed)
components/
  bedrest_protocol/ Portable command encoder + payload parser (host-testable)
  bedrest_config/   NVS-backed runtime config store
  ota_update/       GitHub release check + esp_https_ota install, pure
                    version comparison shared with the host tests
.github/workflows/  CI: test → build firmware → release on tag
docs/               User and developer documentation
scripts/            Release helper scripts
```

## Flash backups

The XIAO's flash holds the bootloader, partition table, app, **and NVS**
(WiFi/MQTT/bed configuration). To avoid re-provisioning after an erase or a
bad OTA:

```sh
make backup-flash FLASH_DEVICE=/dev/ttyACM0    # dump to backups/
make restore-flash FLASH_DEVICE=/dev/ttyACM0   # restore newest backup
```

`restore-flash` writes the full image back at 0x0, so the device comes up
exactly as it was — no setup wizard needed. Backups are gitignored (they
contain WiFi credentials).

> **Note:** stop any running serial monitor before backing up or flashing —
> it holds `/dev/ttyACM0` exclusively.

## Releasing

1. Commit your changes to `main`.
2. Tag: `git tag -s vX.Y.Z -m "Release vX.Y.Z: ..."` and push the tag.
3. CI builds, tests, and publishes the release with all assets attached.
4. Devices on older versions will pick it up via OTA (version check compares
   the stamped image version against the latest release tag).

Tags are signed annotated tags in this repo; always pass `-m` (and/or
`GIT_EDITOR=true`) to tag non-interactively.