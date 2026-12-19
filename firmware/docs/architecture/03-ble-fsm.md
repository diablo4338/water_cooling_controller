# 03 — BLE FSM contract

States `OFF`, `STARTING`, `ADVERTISING`, `CONNECTED`, `STOPPING`, optional `ERROR` for unrecoverable adapter failures. Maintain explicit `initialized`/`controller_enabled` internal adapter state, not as independent app FSM switches.

| Current | Event | Next | Effect |
|---|---|---|---|
| OFF | THERMAL_BUTTON_PRESSED | STARTING | Initialize if first use this uptime, otherwise restart permitted host/controller; open 60 s deadline |
| STARTING | THERMAL_BUTTON_PRESSED | STARTING | Extend deadline, no second init |
| STARTING | BLE_READY | ADVERTISING | Start advertising *only if deadline still valid*, else STOPPING |
| STARTING | BLE_START_FAILED | STOPPING/ERROR | Attempt bounded cleanup; never claim OFF before complete |
| ADVERTISING | THERMAL_BUTTON_PRESSED | ADVERTISING | Extend 60 s deadline |
| ADVERTISING | CLIENT_CONNECTED | CONNECTED | Cancel/stop advertising; capture active connection |
| ADVERTISING | WINDOW_EXPIRED, validated current deadline | STOPPING | Stop advertising and host/controller safely |
| ADVERTISING | ADV_COMPLETE without connection | ADVERTISING or STOPPING | Resume advertising while held or within the post-charge window, otherwise stop |
| CONNECTED | WINDOW_EXPIRED | CONNECTED | Leave client connected until disconnect |
| CONNECTED | THERMAL_BUTTON_PRESSED | CONNECTED | Ignore for BLE |
| CONNECTED | CLIENT_DISCONNECTED after committed PAIR_FINISH | ADVERTISING | Start a fresh 60 s normal connection window or keep the charging window held |
| CONNECTED | Other CLIENT_DISCONNECTED | ADVERTISING or STOPPING | Resume only during charging or within the remaining post-charge window |
| STOPPING | THERMAL_BUTTON_PRESSED | STOPPING | Record restart requested |
| STOPPING | BLE_STOPPED | OFF or STARTING | OFF if no pending press; else STARTING with fresh window |
| STOPPING | BLE_STOP_FAILED | ERROR | Bounded recovery or safe restart, no premature sleep |

## Charging events

BLE owns a single window. `CHARGING_STARTED` opens or holds it without
extending the separate host startup watchdog or enabling automatic pairing.
`CHARGING_FINISHED` restores a 60-second deadline measured from confirmation,
including time spent connected. `CHARGING_DETECTION_FAILED` cancels a held
or post-charge window immediately. An ordinary timed window remains available.
Neither event disconnects an active client. If the stack resets while a window
is held, retry after confirmed shutdown and five seconds of backoff while awake.
After deep sleep, detection starts from fresh measurements.

## SW2 on GPIO3

The dispatcher samples active-low SW2 with a monotonic clock. An active press
blocks sleep until release is stable for 30 ms. The release time determines
exactly one action, excluding the debounce interval.

| Held before release | Action |
|---|---|
| Under 5 s | Request MAIN for 60 s and cancel any PAIR advertisement. Leave a connected session alone. |
| 5 s to under 10 s | Clear all trust entries and request pairing, preserving runtime settings |
| 10 s or more | Restore runtime defaults, clear all trust entries and request pairing |

Power-on, thermal input and charging never activate pairing, even with an empty trust store. Only a physical SW2 hold of at least five seconds enables PAIR.

GAP captures the committed finish handle before clearing session state.
Only the matching disconnect event can reopen advertising in the BLE FSM.
The termination timer requests a disconnect and does not start the window.


On boot after cold boot or Deep Sleep: BLE **not initialized**, FSM `OFF`. Keep NimBLE startup out of normal `app_main` path without a window. Current firmware already gates stack startup via `load_runtime_window_remaining_ms()`. Preserve that behavior while refactoring. `menuconfig` enables BLE code but does not itself turn the radio on.

No `esp_bt_controller_deinit()` in repeatable active-session stop/start, no irreversible `esp_bt_mem_release()`. Correct NimBLE host shutdown must be confirmed against installed ESP-IDF version. Radio fully quiet before claiming `OFF`; advertising stopped is not identical to stopped controller. Power Manager must not sleep while BLE is STARTING, ADVERTISING, CONNECTED or STOPPING.

Policy exception knowingly retained: connected BLE client can hold device awake beyond 60 s until disconnect. Do not silently add a hard connection deadline; report it as energy-use risk.
