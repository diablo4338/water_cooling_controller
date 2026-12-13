#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "event_bus.h"
#include "runtime_core.h"
#include "power_manager.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

struct host_queue {
    size_t capacity;
    size_t item_size;
    size_t head;
    size_t tail;
    size_t count;
    unsigned char *items;
};

struct host_semaphore {
    bool taken;
};

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size) {
    struct host_queue *queue = calloc(1, sizeof(*queue));
    if (!queue) return NULL;
    queue->items = calloc(length, item_size);
    if (!queue->items) {
        free(queue);
        return NULL;
    }
    queue->capacity = length;
    queue->item_size = item_size;
    return queue;
}

BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait) {
    (void)wait;
    if (!queue || queue->count == queue->capacity) return pdFALSE;
    memcpy(queue->items + queue->tail * queue->item_size, item,
           queue->item_size);
    queue->tail = (queue->tail + 1U) % queue->capacity;
    ++queue->count;
    return pdTRUE;
}

BaseType_t xQueueSendFromISR(QueueHandle_t queue, const void *item,
                             BaseType_t *higher_priority_task_woken) {
    if (higher_priority_task_woken) *higher_priority_task_woken = pdFALSE;
    return xQueueSend(queue, item, 0);
}

BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait) {
    (void)wait;
    if (!queue || queue->count == 0U) return pdFALSE;
    memcpy(item, queue->items + queue->head * queue->item_size,
           queue->item_size);
    queue->head = (queue->head + 1U) % queue->capacity;
    --queue->count;
    return pdTRUE;
}

UBaseType_t uxQueueMessagesWaiting(QueueHandle_t queue) {
    return queue ? (UBaseType_t)queue->count : 0U;
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    return calloc(1, sizeof(struct host_semaphore));
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t wait) {
    (void)wait;
    if (!semaphore || semaphore->taken) return pdFALSE;
    semaphore->taken = true;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore) {
    if (!semaphore) return pdFALSE;
    semaphore->taken = false;
    return pdTRUE;
}

void vTaskDelay(TickType_t ticks) {
    (void)ticks;
}

static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures;                                                        \
        }                                                                      \
    } while (0)

static runtime_event_t event_with_id(uint32_t id) {
    runtime_event_t event = runtime_event_make(RTEVT_THERMAL_BUTTON_PRESSED, 0);
    event.request_id = id;
    return event;
}

static int64_t now;
static bool armed;
static bool high;
static void noop(void) {}
static int64_t clock_us(void) { return now; }
static bool level(bool value) { high = value; return true; }
static bool arm(uint64_t us) { armed = true; return true; }
static bool stop(void) { armed = false; return true; }
static bool active(void) { return armed; }

static void test_overflow_during_playback(void) {
    const buzzer_io_t io = {
        .lock = noop, .unlock = noop, .now = clock_us,
        .level = level, .arm = arm, .stop = stop, .armed = active,
    };
    buzzer_fsm_config_t config = {
        .enabled = true, .button_ms = 100, .low_ms = 500, .threshold_mv = 7000,
    };
    runtime_core_t core;
    runtime_core_init(&core, NULL, &config, NULL, true, false, 0, true, false, 1);
    CHECK(buzzer_fsm_init(&core.buzzer, &io));
    CHECK(event_bus_lock_dispatch(0));
    now = 100;
    CHECK(buzzer_try_play(&core.buzzer, &config, BUZZER_PATTERN_NORMAL, now));
    event_bus_unlock_dispatch();

    CHECK(event_bus_lock_dispatch(0));
    CHECK(event_bus_begin_sleep_gate());
    CHECK(!event_bus_lock_dispatch(0)); /* no admission past the final gate */
    power_snapshot_t snapshot = {
        .load_state = LOAD_FSM_IDLE, .ble_state = BLE_FSM_OFF,
        .buzzer_state = buzzer_fsm_state(&core.buzzer),
    };
    CHECK(!power_manager_can_sleep(&snapshot));
    event_bus_cancel_sleep_gate();
    event_bus_unlock_dispatch();

    runtime_event_t filler = runtime_event_make(RTEVT_NONE, 0);
    for (unsigned i = 0; i < EVENT_BUS_DEPTH; ++i) CHECK(event_bus_publish(&filler));
    runtime_event_t low = runtime_event_make(RTEVT_INA_SAMPLE_OK, 200);
    low.monotonic_timestamp_us = 200;
    low.voltage_v = 6;
    low.current_ma = 200;
    low.context = MEASURE_PERIODIC;
    CHECK(event_bus_publish(&low)); /* forced into overflow */
    runtime_event_t next;
    CHECK(event_bus_receive(&next, 0));
    filler.request_id = 99;
    CHECK(event_bus_publish(&filler));
    now = core.buzzer.phase_deadline_us;
    armed = false;
    buzzer_timer_elapsed(&core.buzzer);
    CHECK(!high);
    for (unsigned i = 0; i < EVENT_BUS_DEPTH; ++i) CHECK(event_bus_receive(&next, 0));
    CHECK(next.request_id == 99);
    CHECK(event_bus_receive(&next, 0));
    CHECK(next.kind == RTEVT_INA_SAMPLE_OK);
    runtime_command_list_t commands = {0};
    runtime_core_step(&core, &next, now + 1, &commands);
    CHECK(core.warning.low_alerted && !high);
    CHECK(core.buzzer.operation_id == 1);
    CHECK(event_bus_lock_dispatch(0));
    CHECK(event_bus_begin_sleep_gate());
    snapshot.buzzer_state = buzzer_fsm_state(&core.buzzer);
    CHECK(power_manager_can_sleep(&snapshot));
    CHECK(!event_bus_lock_dispatch(0));
    event_bus_cancel_sleep_gate();
    event_bus_unlock_dispatch();
}

int main(void) {
    CHECK(event_bus_init());
    test_overflow_during_playback();

    CHECK(event_bus_begin_sleep_gate());
    runtime_event_t during_sleep = event_with_id(10);
    CHECK(event_bus_publish_isr(&during_sleep));
    CHECK(event_bus_sleep_abort_requested());
    CHECK(event_bus_pending() == 1U);
    event_bus_cancel_sleep_gate();
    runtime_event_t received;
    CHECK(event_bus_receive(&received, 0));
    CHECK(received.request_id == 10U);

    CHECK(event_bus_begin_sleep_gate());
    CHECK(event_bus_publish(&during_sleep));
    CHECK(event_bus_sleep_abort_requested());
    event_bus_cancel_sleep_gate();
    CHECK(event_bus_receive(&received, 0) && received.request_id == 10U);

    runtime_event_t queued_before_motion = event_with_id(11);
    runtime_event_t motion = runtime_event_make(RTEVT_WHEEL_MOTION_CONFIRMED, 0);
    motion.request_id = 12;
    CHECK(event_bus_publish(&queued_before_motion));
    CHECK(event_bus_publish(&motion));
    CHECK(event_bus_receive(&received, 0));
    CHECK(received.request_id == 11U);
    CHECK(received.kind == RTEVT_THERMAL_BUTTON_PRESSED);
    CHECK(event_bus_receive(&received, 0));
    CHECK(received.request_id == 12U);
    CHECK(received.kind == RTEVT_WHEEL_MOTION_CONFIRMED);

    for (uint32_t id = 0; id < EVENT_BUS_DEPTH; ++id) {
        runtime_event_t event = event_with_id(id);
        CHECK(event_bus_publish_isr(&event));
    }
    runtime_event_t overflow = event_with_id(EVENT_BUS_DEPTH);
    CHECK(event_bus_publish_isr(&overflow));
    CHECK(event_bus_overflow_count() > 0U);
    CHECK(event_bus_pending() == EVENT_BUS_DEPTH + 1U);
    CHECK(!event_bus_delivery_faulted());
    for (uint32_t id = 0; id <= EVENT_BUS_DEPTH; ++id) {
        CHECK(event_bus_receive(&received, 0));
    }
    CHECK(!event_bus_delivery_faulted());

    for (uint32_t id = 0; id < EVENT_BUS_DEPTH + 16U; ++id) {
        runtime_event_t event = event_with_id(id);
        (void)event_bus_publish_isr(&event);
    }
    CHECK(event_bus_delivery_faulted());
    while (event_bus_receive(&received, 0)) {}
    CHECK(event_bus_pending() == 0U);
    CHECK(event_bus_delivery_faulted());

    power_snapshot_t snapshot = {
        .ble_state = BLE_FSM_OFF,
        .load_state = LOAD_FSM_WORKING,
        .buzzer_state = BUZZER_FSM_IDLE,
    };
    CHECK(power_manager_can_sleep(&snapshot));
    snapshot.reed_detection_pending = true;
    CHECK(!power_manager_can_sleep(&snapshot));
    CHECK(power_manager_sleep_block_reason(&snapshot) ==
          POWER_BLOCK_REED_DETECTOR);
    snapshot.reed_detection_pending = false;
    snapshot.event_pending = true;
    CHECK(power_manager_sleep_block_reason(&snapshot) == POWER_BLOCK_EVENT);
    snapshot.event_pending = false;
    CHECK(power_manager_can_sleep(&snapshot));

    if (failures != 0) {
        fprintf(stderr, "%d event-bus assertions failed\n", failures);
        return EXIT_FAILURE;
    }
    puts("event bus tests passed");
    return EXIT_SUCCESS;
}
