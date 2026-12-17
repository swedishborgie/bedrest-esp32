# Configuration

This guide covers the setup wizard, reconfiguring the device after
provisioning, and resetting to factory defaults.

## The setup wizard

On first boot (or after an NVS erase) the device starts an open WiFi access
point named `bedrest-setup-xxxxxx`, where the suffix is derived from the
device MAC. Join it from your phone or laptop:

1. Connect to **`bedrest-setup-xxxxxx`** (open, no password).
2. A "sign in to network" prompt should appear automatically — the device
   hijacks DNS so any URL you type lands on the portal. If not, browse to
   <http://192.168.4.1/> directly.
3. Fill in the form:

| Field | What it is |
|-------|------------|
| **WiFi network** | Pick from the scanned list or type an SSID manually |
| **WiFi password** | Your home WiFi password |
| **MQTT broker URI** | e.g. `mqtt://192.168.1.10:1883` or `mqtt://broker.local` (port 1883 is the default and can be omitted) |
| **MQTT username / password** | Optional; leave blank for an unauthenticated broker |
| **Bed MAC address** | The Bluetooth MAC of your bed's controller (printed on / documented with the bed) |
| **Bed label** | A short name for this bed, e.g. `lisa`. Used as the MQTT topic root: `bedrest/<label>/...` |
| **Firmware update server URL** | Optional. Leave blank to use the default (this project's GitHub repo). See [OTA Updates](ota-updates.md) |

4. Tap **Save & reboot**.

The setup AP is torn down, the device connects to your WiFi network, then to
the MQTT broker, then to the bed over BLE. State publishing and Home
Assistant discovery begin immediately.

## Reconfiguring later

You do **not** need to re-run the wizard or reflash to change settings. The
same configuration form is served on the device's LAN address(es) at all
times — find the IP in your router's DHCP list or in the serial logs
(`make monitor`).

Saves apply live:

- WiFi / MQTT changes reconnect the relevant service without a reboot.
- Changing the **bed MAC** or **label** triggers a reboot (topics and BLE
  connections are rebuilt from scratch).

Secrets (WiFi password, MQTT password) are masked as `********` in the form;
submitting the form unchanged keeps the stored secret, while clearing a field
explicitly removes it.

## Resetting to factory defaults

To wipe all stored configuration (WiFi, MQTT, bed MAC, label, OTA URL):

```sh
esptool.py --chip esp32s3 --port /dev/ttyACM0 erase_flash
```

or with the container tooling:

```sh
make erase-flash FLASH_DEVICE=/dev/ttyACM0
```

After erasing, reflash the firmware and run the setup wizard again.

> **Prefer a backup?** Use `make backup-flash` before erasing to save the
> full flash image (including NVS), then `make restore-flash` to put it back
> later without re-provisioning. See [Development](development.md).

## Troubleshooting configuration

- **Portal doesn't appear**: join `bedrest-setup-xxxxxx` manually and browse
  to <http://192.168.4.1/> directly. Some desktop browsers don't auto-popup.
- **Device keeps falling back to the portal**: after 5 failed initial WiFi
  connection attempts it reopens the setup AP. Check the password/SSID. Once
  it has connected successfully at least once, later disconnects are treated
  as transient AP outages and retried indefinitely instead.
- **MQTT won't connect**: check the broker URI (scheme + host + port), and
  watch the serial log for DNS or auth errors: `make monitor`.