# Load controller firmware

The normal firmware path restores its RTC state and load output, samples the NTC on ADC1_CH0
and INA226, advances the load state machine, applies a static DC output, and enters
deep sleep for the configured interval (default 5 seconds). Boot and measurement time is additional.
BLE is started only in the pairing/authorization service window.

The current charging indication, timer-only sleep scheduling, reed observation,
and RTC continuation are described in [Charging and sleep](../firmware/docs/architecture/07-charging-sleep.md).

## Current defaults

- Initial state after power-on, reset or invalid retained state: `idle`, load off.
- Button: NTC on J3, read through GPIO0. GPIO2 goes low to enable Q6 during sampling.
  A press occurs when the current valid temperature is at least 2 °C above the
  median of the preceding five valid readings. Five readings are needed before
  the first press can be detected. Invalid ADC data leaves the button state and
  the history unchanged. The runtime samples periodically, so a
  transient that begins and ends between samples cannot be detected.
- `idle` + a new press: `working`, load at 100%.
- `working`: button presses do not change the state, but each newly detected
  press sounds a cue: 0.5 seconds above the buzzer voltage threshold, or 1.5
  seconds below it. The threshold check uses the latest valid INA voltage,
  retained across timer wakeups until a newer valid sample is available.
- Absolute INA current below 100 mA continuously for 300 seconds permits
  shutdown only after the reed detector confirms stopping. Unknown wheel state
  does not permit shutdown. Confirmed motion resets the low-current timer;
  riding with the light off keeps the output powered without startup beeps.
  A sample at/above the threshold or a failed INA read also resets the timeout.
- After timeout, the button must be released and pressed again to restart.
- GPIO8 LED is on while the thermal button is pressed and off after release.
- GPIO7 buzzer sounds for 0.5 seconds on a new thermal-button press. If the INA
  bus voltage is below the buzzer threshold at startup, it sounds for 1.5 seconds.
  After more than 10 seconds of valid readings below the threshold, it sounds for
  1 second once per low-voltage episode. An invalid or recovered reading resets
  the low-voltage timer. A simultaneous press uses only the 1.5-second signal.
  The global `buzzer_enabled` flag disables every type of new sound. The
  playback function checks the current parameter when executing a command;
  a muted command completes silently. An already playing sound may finish.
  The normal command queue, timers and sleep cycle are unchanged; there is no
  separate mute event, queue cleanup or configuration generation counter.
- Pressing the GPIO3 reset button clears all trusted clients, writes factory
  runtime parameters to NVS, disconnects the active client and opens pairing.
  The reset runs once while the button is held, including across deep sleep.
  Deep Sleep wakeup uses only the configured timer; GPIO wakeup is not enabled.
  A press during sleep is handled only if the button remains held until the
  next timer wake.

The temperature delta and other runtime settings are stored in NVS and configured
over BLE. The delta defaults to 2 °C and is encoded in 0.1 °C steps.
The battery display and runtime estimate use a factory voltage range of 6.6–8.4 V.
The firmware validates packet length, field ranges and voltage ordering
before saving the complete configuration. An invalid BLE write leaves the
active configuration unchanged.
The 39-byte BLE configuration requires an ATT MTU of at least 42.
[NVS settings](client_configuration_changes.md#persistent-settings) use
permanent field IDs independent of BLE offsets. The delay between completed
cycles defaults to 250 ms.
With prevent_sleep_while_working enabled, both sleep modes are blocked
in WORKING. Low current and confirmed wheel stop still drive shutdown.
Only a confirmed OFF allows IDLE, where other sleep blockers still apply.
The buzzer threshold (default 7 V, 0 disables voltage alerts), low-voltage delay
(10 s), the three signal durations (0.5 / 1 / 1.5 s), and global buzzer enable
can be changed over BLE. Once the controller confirms disabling the buzzer, the
client displays its remaining buzzer settings as read-only.
The GPIO3 global reset restores the factory values for every runtime parameter,
including the 2 °C delta. The active parameters change after the NVS write succeeds.

## Retention and outputs

`load_state_t`, including the five-reading temperature history, low-current start
timestamp and previous button state, is stored in RTC memory. System time (`gettimeofday`, RTC-backed in the
current ESP32-C3 configuration) includes deep sleep; the uptime timer does not.
No NVS writes are made per wakeup. Pairing credentials continue to use the existing
NVS storage and authorization protocol.
The low-voltage timer and one-alert-per-episode flag are also retained in RTC memory.

| Output | Off (0%) | On (100%) |
| --- | --- | --- |
| GPIO10, load enable | 0 | 1 |

GPIO10 uses per-pin hold and deep-sleep hold. On wake, the driver restores
the output latch and direction before releasing hold. This follows the [ESP32-C3 GPIO hold requirements](https://docs.espressif.com/projects/esp-idf/en/v5.4/esp32c3/api-reference/peripherals/gpio.html).
Retention covers deep sleep, not loss of power.

| GPIO | Boot and sleep behavior |
| --- | --- |
| 0 | ADC1 channel 0 configured on the first NTC read |
| 1, 4 | Battery ADC circuit unused. Firmware leaves both pins unconfigured and reads voltage from INA226 |
| 2 | Held HIGH, driven LOW only for NTC measurements |
| 3, 18 | Pulled-up SW2 and reed inputs. Only SW2 requests GPIO wake from light sleep |
| 5, 6 | INA226 SDA and SCL with external pull-ups. Leave the bus released between transfers |
| 7 | Buzzer LOW before NVS initialization and held LOW during sleep |
| 8 | Active-low LED held at the last button indication, restored from RTC history |
| 9, 19, 20, 21 | BOOT strap, unconnected pad and UART0 RX/TX respectively. No application hold |

Sleep preparation requires an idle buzzer. Both sleep modes latch GPIO2,
7 and 8 individually alongside GPIO10. A cancelled sleep or light sleep return
releases these holds even after partial setup. On deep sleep wake the firmware
preloads each output before releasing its individual hold.

INA uses a fresh triggered shunt/bus conversion and polls the conversion-ready
flag with a bounded timeout, following the [INA226 datasheet](https://www.ti.com/lit/ds/symlink/ina226.pdf).
The NTC driver averages eight calibrated ADC readings and accounts for R29 in parallel with the sensor.

## BLE connection window

A new press of the temperature button opens BLE advertising for 60 seconds. The
same median-and-delta decision drives the load command and BLE window. The current
reading is added to the history after comparison; as the median catches up to a
warmer temperature, the button releases. Another window requires a new press.

If the trust store is empty, the connection window advertises the pairing service.
Otherwise it advertises the authorization service for an existing client.

During the window, the MCU stays awake and continues sampling/control approximately
once per second. A successful GAP connection blocks deep sleep for the complete
connection lifetime, including after the 60-second window expires. After disconnect,
the MCU keeps advertising only for any time left in the original window and then
returns to its sleep cycle. An authorized client can read the current controller
state, thermal-button state, temperature, INA bus voltage and INA current. Each value also supports
notifications. Notifications are published after every runtime sampling cycle
while subscribed; invalid sensor readings are represented as IEEE-754 `NaN`.
BLE connections cannot persist through deep sleep.

| Metric | Encoding |
| --- | --- |
| Controller state | `uint8`: 0 = idle, 1 = working, 2 = need charging |
| Thermal button | `uint8`: 0 = released, 1 = pressed |
| Temperature | little-endian `float32`, degrees Celsius |
| INA bus voltage | little-endian `float32`, V |
| Current | little-endian `float32`, mA |

## Validation on hardware

Unity tests in `firmware/tests/ble_protocol/test_load_state.c` cover the median
boundary, rolling history, retained timeout, invalid measurements and restart.
`firmware/tests/ble_protocol/test_runtime_config.c` verifies that factory
configuration is committed and reloaded from NVS.
`firmware/tests/ble_protocol/test_buzzer_logic.c` checks timing, invalid readings,
retention and combined-signal priority. Host FSM tests cover button cues while
working, voltage-based duration selection and queuing during another buzzer cue.
They are included in the existing `PAIR_RUN_TESTS` build.

Check GPIO3, GPIO10, GPIO2 and the GPIO8 LED with an oscilloscope across sleep entry, reset,
bootloader and application wakeup, both on and off. Verify no load interruption
in `working`, five-minute shutdown, sensor-disconnect behavior, SW2 trust
reset, metric read/notifications, and pairing and reauthorization through the service window. These electrical and BLE checks
require a connected board.
