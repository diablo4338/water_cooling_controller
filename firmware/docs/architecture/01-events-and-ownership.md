# 01 — Events, ownership, sequencing

## Components

```
ADC1_CH0 + thermal-edge detector ─┐
INA226 sample adapter            ├──> SERIAL EVENT DISPATCHER ──┬──> Load FSM ───┐
Timer/deadline scheduler         ┤              ▲              ├──> BLE FSM ────┤
NimBLE/GAP callbacks             ┤              │              ├──> Buzzer FSM ─┤
Action completion callbacks      ┘              └── events ──┐ └──> Charging    │
                                                            └────── Monitor     ▼
                                                                       ACTION EXECUTOR
                                                                       GPIO/INA/BLE/
                                                                       timers/buzzer
                                                                              │
                                                                       POWER MANAGER
                                                                       Deep Sleep gate
```

FSM steps are deterministic state + event -> next state + *commands*. Hardware callbacks and timers **publish events only**, do not call other FSMs or directly enter Deep Sleep. All events/state mutations serialized in one worker context. Use a bounded queue or equivalent serializing mechanism for asynchronous producers; non-blocking ISR publication. Ordering across simultaneous producers must not be relied on for correctness.

The FreeRTOS event queue has an eight-event overflow staging ring. If both are full,
publication fails and a sticky delivery fault is raised; sleep remains prohibited and
the dispatcher moves active FSMs to explicit error states. The ISR publisher uses
only `xQueueSendFromISR`, ISR critical sections, and `portYIELD_FROM_ISR`; it never
takes a mutex or logs. A publication made while the sleep gate is armed is still
queued and marks the gate aborted.

The dispatcher acquires its serialization lock before receiving, so no event can be
removed from the queue and hidden in a local variable while the sleep evaluator sees
an empty queue. Arming the gate serializes task-context publication and waits for
in-flight ISR publication; the final queue/fault check also runs before output hold
and once again immediately before the ESP-IDF sleep call. This is an application
publication boundary, not an atomic check-and-sleep guarantee: an interrupt may
arrive after the last check and before `esp_deep_sleep_start()`. Only hardware wake
sources configured for Deep Sleep can recover an event in that final interval.

## Event envelope

Suggested C contracts (illustrative, not drop-in SDK code):

```c
typedef enum {
  EVT_THERMAL_BUTTON_PRESSED,
  EVT_CURRENT_SAMPLE_OK, EVT_INA_SAMPLE_FAILED,
  EVT_VOLTAGE_SAMPLE_OK,
  EVT_LOAD_GPIO_APPLIED, EVT_LOAD_GPIO_FAILED,
  EVT_SETTLE_ELAPSED, EVT_BEEP_FINISHED,
  EVT_WINDOW_EXPIRED, EVT_BLE_READY, EVT_BLE_START_FAILED,
  EVT_CLIENT_CONNECTED, EVT_CLIENT_DISCONNECTED,
  EVT_ADV_COMPLETE, EVT_BLE_STOPPED, EVT_BLE_STOP_FAILED,
  EVT_DEADLINE_CHECK
} event_kind_t;
typedef enum { MEASURE_PERIODIC, MEASURE_STARTUP, MEASURE_SHUTDOWN } measure_context_t;
typedef struct {
  event_kind_t kind;
  uint32_t operation_id;  // identify owning operation; 0 for unsolicited events
  measure_context_t context;
  int64_t timestamp_us;
  // tagged payload: current_ma, voltage_v, error code, conn_handle etc.
} event_t;
```

A combined INA226 sample can be represented as one `INA_SAMPLE_OK` with both values rather than two events. `EVT_INA_SAMPLE_FAILED` must be sent once per failed *request*, with its `operation_id` and context. Do not confuse raw driver call results with a command to beep. Physical output changes must be acknowledged (`EVT_LOAD_GPIO_APPLIED`) before a settle deadline starts.

## Producers and consumers

| Producer | Event | Consumers | Required semantics |
|---|---|---|---|
| Thermal detector (ADC1_CH0) | `THERMAL_BUTTON_PRESSED` | Load, BLE | One rising edge; skip invalid ADC readings; no implicit repeat |
| INA226 adapter | `INA_SAMPLE_OK` | Load for current; Buzzer for requested voltage | Correlated request id/context; only valid finite values |
| INA226 adapter | `INA_SAMPLE_FAILED` | Load and Buzzer | Load resets low-current pending; Buzzer decides from operation context |
| INA226 adapter and scheduler | Periodic samples, failures and deadline checks | Charging Monitor | Dispatcher correlates periodic request IDs before delivery |
| Charging Monitor | `CHARGING_STARTED`, `CHARGING_FINISHED`, `CHARGING_DETECTION_FAILED` | BLE FSM | Deliver synchronously under the dispatcher lock before sleep evaluation |
| Load GPIO executor | `LOAD_GPIO_APPLIED/FAILED` | Load, Buzzer (via dispatcher) | Notify after hardware action; failed ON must not trigger startup success |
| Timer scheduler | `SETTLE_ELAPSED`, `WINDOW_EXPIRED`, `DEADLINE_CHECK` | Buzzer, BLE, Load | Check current deadline/token when delivered; discard stale timer events |
| NimBLE host sync | `BLE_READY` | BLE | Only accepted in matching STARTING generation |
| NimBLE GAP | `CLIENT_CONNECTED`, `CLIENT_DISCONNECTED`, `ADV_COMPLETE` | BLE | Capture and validate session handle/generation |
| BLE adapter | `BLE_STOPPED/FAILED` | BLE | Confirm host/controller truly quiescent before OFF |
| Buzzer executor | `BEEP_FINISHED` | Buzzer | One completion per pattern ID |
| Buzzer FSM | `BUZZER_DONE(reason, operation_id)` | Load | `SHUTDOWN` completion unblocks physical load OFF; `STARTUP` merely completes the cue |
| Dispatcher/action executor | `ACTION_FAILED(command_kind, operation_id, request_id)` | Owning FSM | Report rejected submissions and timer/buzzer execution failures; never synthesize hardware success |

The Charging Monitor owns charge detection independently of the load's
`NEED_CHARGING` indication. It consumes signed current from periodic measurements.
Two consecutive negative samples confirm charging. A single negative sample
blocks sleep until confirmation, rejection or timeout. During detection the
scheduler requests measurements at 1 Hz even during the low-battery indication.
The first nonnegative sample starts a five-second interval. A negative sample
cancels it. Only a fresh nonnegative measurement can confirm completion.
Periodic requests time out after 1.5 s. A three-second gap in active detection,
a failed measurement or nonfinite current invalidates detection.

## Critical rules
- `REQUEST_ID`: unique within uptime; late/stale voltage results must never change another operation or cause a beep.
- Give every timeout a generation/token; a stale window timeout must not defeat a new button press.
- Button events while BLE STARTING extend its deadline; ADVERTISING extends deadline; CONNECTED ignores for BLE; STOPPING remembers request for restart after stop. Load WORKING ignores new presses.
- Never block dispatcher for the one-second load settling, audio playback, INA conversion, or BLE shutdown. Completion events are the synchronization point.
- `gettimeofday()` is wall-clock, **not monotonic**. Specify a monotonic-across-deep-sleep source or robust elapsed-time strategy for load low-current timing; `esp_timer_get_time()` alone resets after deep sleep. If preserving existing wall-clock approach, test time discontinuities and record its limitation.
- Runtime snapshot used by GATT reflects confirmed physical output and fresh measurement, not a prematurely changed FSM mode.
- Action-queue submission failure is delivered synchronously to the FSMs under the dispatcher lock as `ACTION_FAILED`. An accepted command is not an acknowledgment; only physical/action completion events advance success states. Exhausted GPIO-off retries enter `LOAD_ERROR` and never claim `LOAD_IDLE`.
