# Home Assistant Integration

The device publishes **MQTT discovery** configs on every connect, so the bed
appears in Home Assistant automatically — no YAML, no manual entity setup.

## Getting started

1. Make sure the [MQTT integration](https://www.home-assistant.io/integrations/mqtt/)
   is set up in Home Assistant (*Settings → Devices & Services → MQTT*) and
   pointed at the same broker as the bed device.
2. Power the bed device. Within seconds it publishes discovery configs and a
   new device **`<label>` Bed** appears (e.g. "lisa-bed Bed").
3. Add its entities to dashboards however you like.

Discovery configs are retained on
`homeassistant/<component>/bedrest_<label>_<entity>/config` and re-published
on every connect, so they survive Home Assistant reinstalls. Entity renaming
and area assignments done in the HA UI persist; wiping and re-adding the MQTT
integration restores the firmware defaults.

## What you get

| Entity type | Entities | Range / values |
|-------------|----------|----------------|
| **Number** | Head Position, Foot Position | 0–100 (percent of travel) |
| **Number** | Head Massage, Foot Massage | 0–10 (intensity) |
| **Button** | Flat, Zero-G, Anti Snore | one-shot positions/presets |
| **Button** | Stop Timer, Light Toggle | |
| **Button** | Memory Save/Recall 1–4 | preset management |
| **Button** | Head Up/Down, Foot Up/Down, massage jog | latching motion — see below |
| **Select** | Full Body Massage | programs 1–4 |
| **Binary sensor** | Bed Connectivity | online/offline (MQTT availability) |
| **Text sensor** | Firmware Version | running firmware version |
| **Text sensor** | Latest Version | newest release seen by the last update check |
| **Text sensor** | OTA Progress | install progress percentage while updating |

## Press-and-hold motion

Native Lovelace buttons fire on tap only, but the motion commands
(`headup`, `headdown`, `footup`, `footdown`, massage jog) **latch**: they
start moving and stay moving until stopped. For a true press-and-hold
experience, wire mouse/touch events to press and stop:

```yaml
type: custom:button-card
name: Head Up (hold)
entity: button.lisa_bed_head_up   # or use tap_action with service data
tap_action:
  action: fire-dom-event
  browser_mod:
    service: browser_mod/javascript
    data:
      javascript: >
        document.addEventListener('mousedown', () =>
          hass.callService('button', 'press', {entity_id: 'button.lisa_bed_head_up'}));
        document.addEventListener('mouseup', () =>
          hass.callService('mqtt', 'publish', {topic: 'bedrest/lisa_bed/cmd',
          payload: '{"cmd":"stopmotion"}'}));
```

Any Lovelace JS snippet or browser_mod card can do this. The firmware side is
already complete — and even if the release event never arrives, the motion
watchdog force-stops the bed after 60 seconds (configurable), so a lost
"stop" can never leave the bed moving.

### Simpler alternative: timed motion

For "move for N seconds" behavior with native entities, send a timeout from
an automation or script:

```yaml
service: mqtt.publish
data:
  topic: bedrest/lisa_bed/cmd
  payload: '{"cmd":"headup","timeout_ms":3000}'
```

The bed moves head-up for 3 seconds and stops automatically.

## Example dashboard snippet

A minimal Lovelace card set for the essentials:

```yaml
type: entities
title: Lisa's Bed
entities:
  - number.lisa_bed_head_position
  - number.lisa_bed_foot_position
  - entity: button.lisa_bed_flat
  - entity: button.lisa_bed_zero_g
  - entity: select.lisa_bed_full_body_massage
  - entity: binary_sensor.lisa_bed_connectivity
```

## Manual YAML (no discovery)

If you prefer configuring entities by hand, the raw topics are documented in
the [README](../README.md#mqtt-reference). For example, a position slider is
just an `mqtt.number`:

```yaml
mqtt:
  number:
    - name: Bed Head Position
      state_topic: bedrest/lisa_bed/state/head_pos
      command_topic: bedrest/lisa_bed/cmd
      command_template: '{"cmd":"headposition","value":{{ value_json.value }}}'
      min: 0
      max: 100
```

## Firmware update entities

The *Firmware Version*, *Latest Version*, and *OTA Progress* text sensors
back the update workflow described in [OTA Updates](ota-updates.md): press
**Check for Update** / **Install Update** from the device page, or build an
automation around `state/latest_version` vs `state/firmware_version`.