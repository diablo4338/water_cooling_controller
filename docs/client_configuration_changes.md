# BLE controller settings

Update the Android client and controller firmware together. The configuration
characteristic carries a fixed 39-byte packet. The first two bytes identify
the request and the remaining 37 bytes hold the settings. The response is
four bytes. Neither packet carries a version number.

## Sleep type

Byte 33 is `sleep_type`, an unsigned byte with values
`0` for deep sleep and `1` for light sleep. The default is deep sleep.
Use a “Тип сна” selector with “Тяжёлый” and “Лёгкий” choices.
Invalid values return `CONFIG_STATUS_RANGE` with field ID 17.
The new `sleep_ms` interval applies to both modes.

Light sleep stops NimBLE using `nimble_port_stop()`, waits for the host loop
to return, deletes its FreeRTOS task, then calls `nimble_port_deinit()`.
ESP-IDF 5.4.4 implements controller disable/deinit inside that last call.
BLE starts through the existing button event handling. Waking from light sleep
does not initialize BLE. The scheduler resumes with its existing deadlines.

References

- [ESP-IDF 5.4 sleep modes](https://docs.espressif.com/projects/esp-idf/en/v5.4/esp32c3/api-reference/system/sleep_modes.html)
- [ESP-IDF 5.4 NimBLE API](https://docs.espressif.com/projects/esp-idf/en/v5.4/esp32c3/api-reference/bluetooth/nimble/index.html)

The main BLE service UUID is
`0814951d-ca1b-4581-b1af-9c4f2ca96e90`.

## Characteristics

| Purpose | UUID | Properties | Payload |
|---|---|---|---|
| Runtime configuration | `dc881986-aada-4764-bfb9-d79326a6c03a` | Read, Write | 39-byte packet |
| Configuration result | `11d1283c-ad34-406d-9d96-7a11c69db086` | Read, Notify | 4-byte result |
| Load state metric | `a1b2c3d4-0b1c-4a2b-9c3d-4e5f60718281` | Read, Notify | One-byte state value |

Configuration access requires the existing authenticated data-access
permission. Write the entire configuration blob; individual fields are not
written separately. A successful write is persisted to NVS before the active
configuration changes. The result characteristic also sends a notification
after each write.

## Configuration wire layout

All multibyte
integers are unsigned and little-endian. Offsets are zero-based.

| Offset | Size | Field / header | Type | Behavior |
|---:|---:|---|---|---|
| 0 | 2 | `request_id` | `uint16` | Client correlation ID; echoed in the result |
| 2 | 2 | `idle_current_ma` | `uint16` | Existing field; idle and charging current threshold |
| 4 | 2 | `voltage_min_mv` | `uint16` | Existing field; battery display lower voltage bound |
| 6 | 2 | `voltage_max_mv` | `uint16` | Existing field |
| 8 | 4 | `idle_timeout_s` | `uint32` | Existing field |
| 12 | 2 | `button_delta_deci_c` | `uint16` | Existing field |
| 14 | 2 | `tick_ms` | `uint16` | Delay after a completed cycle |
| 16 | 2 | `low_voltage_threshold_mv` | `uint16` | Low-battery sound and blinking |
| 18 | 2 | `buzzer_low_delay_s` | `uint16` | Existing field |
| 20 | 2 | `buzzer_button_ms` | `uint16` | Existing field |
| 22 | 2 | `buzzer_low_ms` | `uint16` | Existing field |
| 24 | 2 | `buzzer_combined_ms` | `uint16` | Existing field |
| 26 | 1 | `buzzer_enabled` | `uint8` | Existing field; `0` or `1` |
| 27 | 2 | `charging_blink_interval_ms` | `uint16` | Duration of each ON and OFF phase |
| 29 | 2 | `wheel_min_speed_deci_kmh` | `uint16` | Speed stored in 0.1 km/h units |
| 31 | 2 | `wheel_circumference_mm` | `uint16` | Circumference in mm |
| 33 | 1 | `sleep_type` | `uint8` | 0 deep, 1 light |
| 34 | 4 | `sleep_ms` | `uint32` | Maximum sleep interval |
| 38 | 1 | `prevent_sleep_while_working` | `uint8` | 0 off, 1 on |

### Configuration parameters

Every listed configuration field is stored together in the `runtime_cfg/values`
NVS blob and is accessible through the runtime-configuration characteristic.
Every field is writable as part of the full configuration blob and readable
from the same characteristic. The firmware does not require a restart for the
charging blink interval or thresholds; wheel speed and circumference changes are
used by the reed detector on the next startup/wakeup cycle.

Thus, for each field in the table: NVS = yes; BLE = yes; access = readable and
writable; restart = no, except `wheel_min_speed_deci_kmh` and
`wheel_circumference_mm`, which are picked up by the detector on the next
startup/wakeup cycle (not immediately in the current cycle).

For fields whose validation is type-only, the accepted minimum and
maximum below are the full unsigned representation range. `voltage_max_mv` must
also be greater than `voltage_min_mv`.

| Exact field name | Description and units | Type / size | Default | Accepted values | Suggested UI |
|---|---|---:|---:|---|---|
| `idle_current_ma` | Low-current threshold, mA; also used by NEED_CHARGING confirmation and blink measurement | `uint16`, 2 bytes | 100 | 0–65535 | “Low current threshold”, numeric mA input |
| `voltage_min_mv` | Battery display lower voltage bound, mV | `uint16`, 2 bytes | 6600 | 0–65535; must be less than `voltage_max_mv` | “Low battery threshold”, numeric mV input |
| `voltage_max_mv` | Existing upper voltage bound, mV | `uint16`, 2 bytes | 8400 | 0–65535; must be greater than `voltage_min_mv` | “High battery threshold”, numeric mV input |
| `idle_timeout_s` | Existing low-current idle shutdown delay, seconds | `uint32`, 4 bytes | 300 | 0–4294967295 | “Idle timeout”, numeric seconds input |
| `button_delta_deci_c` | Existing thermal-button threshold delta, 0.1 °C | `uint16`, 2 bytes | 20 | 0–65535 | “Button temperature delta”, numeric 0.1 °C input |
| `tick_ms` | Pause between cycles | `uint16` | 250 | 250-1000 | Numeric ms input |
| `sleep_ms` | Timer interval | `uint32` | 5000 | 0-86400000 | Numeric ms input and 4 h preset |
| `prevent_sleep_while_working` | Keep awake in WORKING | `uint8` | 0 | 0 or 1 | Switch |
| `low_voltage_threshold_mv` | Shared low-voltage threshold, mV | `uint16`, 2 bytes | 7000 | 0–65535 | Battery section, volts with three decimal places |
| `buzzer_low_delay_s` | Existing low-voltage buzzer delay, seconds | `uint16`, 2 bytes | 10 | 0–65535 | “Low-voltage buzzer delay”, numeric seconds input |
| `buzzer_button_ms` | Existing button buzzer duration, ms | `uint16`, 2 bytes | 500 | 0–65535 | “Button beep duration”, numeric ms input |
| `buzzer_low_ms` | Existing low-voltage buzzer duration, ms | `uint16`, 2 bytes | 1000 | 0–65535 | “Low-voltage beep duration”, numeric ms input |
| `buzzer_combined_ms` | Existing combined buzzer duration, ms | `uint16`, 2 bytes | 1500 | 0–65535 | “Combined beep duration”, numeric ms input |
| `buzzer_enabled` | Existing buzzer enable flag | `uint8`, 1 byte | 1 | 0 or 1 | “Enable buzzer”, boolean switch |
| `charging_blink_interval_ms` | Duration of each NEED_CHARGING ON phase and each OFF phase, ms | `uint16`, 2 bytes | 200 | 200–60000 | “Charging blink interval”, numeric ms input |
| `wheel_min_speed_deci_kmh` | Minimum speed to confirm motion, in 0.1 km/h (100 means 10.0 km/h) | `uint16`, 2 bytes | 100 | 10–1200 (1.0–120.0 km/h) | “Minimum wheel speed”, decimal km/h input converted to tenths |
| `wheel_circumference_mm` | Wheel circumference used for one-revolution timing, mm | `uint16`, 2 bytes | 2220 | 900-10000 | Wheel circumference, numeric mm input |
| `sleep_type` | Sleep mode | `uint8`, 1 byte | 0 | 0 or 1 | Deep or light sleep |

### Global buzzer switch

`buzzer_enabled = 0` suppresses every type of new sound, including button,
startup, low-voltage, shutdown and measurement-error cues. The playback
function reads the current parameter immediately before executing each beep
and completes a muted command silently. An already playing sound may finish.
Changing the flag does not flush queues, interrupt playback or change sleep
policy. Deep sleep resets runtime queues; active BLE can keep the controller
awake, in which case the same local check applies. Re-enabling permits normal
execution of any remaining commands; there is no special stale-command filter.
See the [buzzer contract](../firmware/docs/architecture/04-buzzer-fsm.md).

The Battery section keeps the low-voltage threshold editable when sound is off.
The same value controls blinking and low-voltage sounds. A zero value disables both.
The NEED_CHARGING entry thresholds are the existing `low_voltage_threshold_mv`
and `idle_current_ma` settings; there are no duplicate threshold fields.
`voltage_min_mv` is the battery display lower bound, not the charging-state
threshold. A zero `low_voltage_threshold_mv` disables low-voltage entry. Low voltage and low current must both be confirmed for five
seconds of RTC-backed wall time, including Deep Sleep between valid samples.
The pending confirmation and its start timestamp survive timer wakeups. A failed
reading or a valid sample outside either low threshold resets confirmation;
time without measurements is not independently treated as a low reading.
The current condition uses absolute measured current and is strictly
below the threshold. Invalid or missing measurements do not count as low.
NEED_CHARGING returns to WORKING when a fresh correlated ON-phase measurement
has voltage at/above the current `low_voltage_threshold_mv` or absolute current above
`idle_current_ma`. Lowering the threshold through BLE takes effect on that next
measurement; setting it to zero also permits recovery. Periodic readings during
blink phases and stale results cannot trigger recovery.

NEED_CHARGING is silent, including thermal presses and ON/OFF blink cycles;
entry cancels any active warning and discards queued button cues.

The reed switch GPIO is a firmware board constant, not a BLE parameter:
`BOARD_REED_SWITCH_GPIO = GPIO_NUM_6`, active-low. The detector is one-shot per
wakeup, is not a Deep Sleep wake source, and only starts if the load is OFF.
Confirmed motion emits `WHEEL_MOTION_CONFIRMED`: the Load FSM runs the same
startup as a thermal-button press (GPIO ON, settling, fresh INA sample and
configured startup sound/error handling). Motion does not initialize BLE or
extend its advertising window.

## Configuration result payload

The result uses four bytes.

| Offset | Size | Field | Encoding |
|---:|---:|---|---|
| 0 | 2 | `request_id` | `uint16`, little-endian |
| 2 | 1 | `status` | `uint8`: `0` OK, `1` format, `2` range, `4` voltage ordering, `5` NVS/flash failure |
| 3 | 1 | `field` | `uint8`: `0` none, `1` idle current, `2` min voltage, `3` max voltage, `4` idle timeout, `5` button delta, `7` sleep interval, `8` low-voltage threshold, `9` low delay, `10` button duration, `11` low duration, `12` combined duration, `13` buzzer enabled, `14` charging blink interval, `15` wheel minimum speed, `16` wheel circumference, `17` sleep type, `18` tick, `19` sleep policy |

## Load state metric

The load-state characteristic remains one byte, both on reads and
notifications. Values are:

| Wire value | State |
|---:|---|
| 0 | `IDLE` |
| 1 | `WORKING` |
| 2 | `NEED_CHARGING` |

No notification payload size or layout changed. Existing clients must accept
the new state value `2`; it denotes an FSM state, not merely the physical GPIO
level (the load is kept ON during the NEED_CHARGING ON phase).

## Current format and examples

An invalid write length returns CONFIG_STATUS_FORMAT without changing settings.

## Persistent settings

The BLE packet and NVS record have independent layouts. The NVS key
`runtime_cfg/values` holds the signature `43 46 47 00` and an unordered set
of entries. Each entry contains a permanent one-byte field ID followed by
a little-endian unsigned 32-bit value. NVS replaces the complete record
on save. Loading never writes to flash.

Assign a new ID for a new setting or an incompatible change in meaning or
units. Never reuse a retired ID. Register defaults and limits in SETTINGS
in runtime_config.c. The BLE codec defines the transport layout separately.

Missing or out-of-range fields use their own defaults. Invalid voltage
bounds reset together. Unknown IDs survive normal saves. A missing or
unrecognized record starts with factory defaults. Factory reset removes
the entire settings key, including unknown fields. Pairing data is separate.

The detector assumes one pulse per wheel revolution and uses
`max_interval_us = round(circumference_mm * 36000 / speed_deci_kmh)`.
Defaults 2220 mm and 100 deci-km/h give 799200 us. Circumference range is
900-10000 mm; its lower bound keeps the pulse interval above the existing
20-ms debounce at the maximum supported speed of 120 km/h.

Example configuration write using request ID `0x1234` and all defaults:

```text
34 12 64 00 C8 19 D0 20 2C 01 00 00 14 00 FA 00
58 1B 0A 00 F4 01 E8 03 DC 05 01 C8 00 64 00 AC 08 00 88 13 00 00 00
```

The payload is exactly 39 bytes. For example, offsets 27–32 encode the
charging interval `0x00C8 = 200 ms`, minimum speed `0x0064 = 100` deci-km/h,
and wheel circumference `0x08AC = 2220 mm`.

Example successful result for request ID `0x1234`:

```text
34 12 00 00
```

### Client implementation checklist

1. Read and write the full 39-byte packet using little-endian integers.
2. Subscribe to the configuration-result characteristic and correlate results
   by the echoed request ID; handle all documented status and field codes.
3. Reject incorrect lengths for both configuration and acknowledgement.
4. Add UI controls for `charging_blink_interval_ms`,
   `wheel_min_speed_deci_kmh`, and `wheel_circumference_mm`, with the documented
   ranges and unit conversions.
5. Treat load state `2` as `NEED_CHARGING`; do not infer state solely from
   whether the physical load output is currently ON.
