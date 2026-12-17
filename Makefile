.PHONY: test build menuconfig clean flash monitor erase-flash backup-flash restore-flash help

# Version metadata stamped into the firmware.
VERSION ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo dev)
COMMIT  ?= $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)

## test: Build and run host-side protocol unit tests (no ESP-IDF needed).
## Uses the vendored cJSON copy in test/vendor/cjson (same version IDF ships).
test:
	@echo "→ Running protocol unit tests..."
	cc -Wall -Wextra -Werror -I components/bedrest_protocol/include -I main \
		-I components/ota_update/include -I test/vendor/cjson \
		test/test_bed_command.c components/bedrest_protocol/bed_command.c \
		components/bedrest_protocol/command_parse.c \
		components/ota_update/src/version_compare.c \
		main/ha_discovery.c test/vendor/cjson/cJSON.c \
		-o /tmp/test_bed_command
	/tmp/test_bed_command

## build: Full firmware build inside the ESP-IDF podman container.
build:
	podman run --rm -v $(CURDIR):/workspace -w /workspace \
		--entrypoint bash docker.io/espressif/idf:release-v5.3 -c \
		". \$$IDF_PATH/export.sh && idf.py set-target esp32s3 && idf.py build"

## menuconfig: Open the configuration UI in the container.
menuconfig:
	podman run --rm -it -v $(CURDIR):/workspace -w /workspace \
		--entrypoint bash docker.io/espressif/idf:release-v5.3 -c \
		". \$$IDF_PATH/export.sh && idf.py menuconfig"

## flash: Flash to a connected XIAO ESP32-S3 over USB-C.
## The XIAO uses the native USB port (no UART bridge), so pass --device for
## whatever /dev/ttyACM* or /dev/ttyUSB* appears when plugged in, e.g.:
##   make flash FLASH_DEVICE=/dev/ttyACM0
FLASH_DEVICE ?= /dev/ttyACM0
flash:
	podman run --rm -it --device $(FLASH_DEVICE) -v $(CURDIR):/workspace -w /workspace \
		--entrypoint bash docker.io/espressif/idf:release-v5.3 -c \
		". \$$IDF_PATH/export.sh && idf.py flash"

## monitor: Serial monitor over the XIAO's native USB port.
monitor:
	podman run --rm -it --device $(FLASH_DEVICE) -v $(CURDIR):/workspace -w /workspace \
		--entrypoint bash docker.io/espressif/idf:release-v5.3 -c \
		". \$$IDF_PATH/export.sh && idf.py monitor"

## erase-flash: Wipe the flash (e.g. to reset NVS config).
erase-flash:
	podman run --rm -it --device $(FLASH_DEVICE) -v $(CURDIR):/workspace -w /workspace \
		--entrypoint bash docker.io/espressif/idf:release-v5.3 -c \
		". \$$IDF_PATH/export.sh && idf.py erase-flash"

## backup-flash: Dump the full 8 MB flash (bootloader + app + NVS config) to
## backups/flash-backup-<timestamp>.bin. Restorable with `make restore-flash`.
## Uses host esptool; stop any serial monitor first (it locks the port).
FLASH_SIZE ?= 0x800000
backup-flash:
	@mkdir -p backups
	@OUT=backups/flash-backup-$$(date +%Y%m%d-%H%M%S).bin; \
	esptool --port $(FLASH_DEVICE) -b 460800 read_flash 0x0 $(FLASH_SIZE) "$$OUT"; \
	echo "Saved $$OUT"

## restore-flash: Write a flash backup back to the device. Pass BACKUP=<file>
## (default: newest in backups/). Full-image write, so it restores NVS config
## too — no re-provisioning needed.
BACKUP ?= $(lastword $(sort $(wildcard backups/flash-backup-*.bin)))
restore-flash:
	@test -n "$(BACKUP)" || { echo "No backup found in backups/; set BACKUP=<file>"; exit 1; }
	esptool --port $(FLASH_DEVICE) -b 460800 write_flash 0x0 "$(BACKUP)"
	@echo "Restored $(BACKUP)"

## clean: Remove build artifacts.
clean:
	podman run --rm -v $(CURDIR):/workspace -w /workspace \
		--entrypoint bash docker.io/espressif/idf:release-v5.3 -c \
		". \$$IDF_PATH/export.sh && idf.py fullclean"

help:
	@grep -E '^## ' Makefile | sed 's/## //'