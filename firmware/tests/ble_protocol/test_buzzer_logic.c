#include <math.h>
#include "unity.h"
#include "runtime_core.h"

void buzzer_tests_force_link(void) {}

static int64_t now;
static bool high;
static bool armed;

static void noop(void) {}
static int64_t clock_us(void) { return now; }
static bool level(bool value) { high = value; return true; }
static bool arm(uint64_t us) { armed = true; return true; }
static bool stop(void) { armed = false; return true; }
static bool active(void) { return armed; }

static const buzzer_io_t io = {
    .lock = noop, .unlock = noop, .now = clock_us,
    .level = level, .arm = arm, .stop = stop, .armed = active,
};

static void init(runtime_core_t *core) {
    const buzzer_fsm_config_t config = {
        .enabled = true, .threshold_mv = 11000, .low_delay_s = 10,
        .button_ms = 500, .low_ms = 1000, .combined_ms = 1500,
    };
    now = 0;
    armed = false;
    runtime_core_init(core, NULL, &config, NULL, true, false, 0, false, false, 0);
    TEST_ASSERT_TRUE(buzzer_fsm_init(&core->buzzer, &io));
}

static void send_sample(runtime_core_t *core, bool press, float voltage, int64_t us) {
    now = us;
    runtime_event_t event = runtime_event_make(
        press ? RTEVT_THERMAL_BUTTON_PRESSED : RTEVT_INA_SAMPLE_OK, us);
    event.voltage_v = voltage;
    event.context = MEASURE_PERIODIC;
    runtime_command_list_t commands = {0};
    runtime_core_step(core, &event, now, &commands);
}

static void finish(runtime_core_t *core) {
    now = core->buzzer.phase_deadline_us;
    armed = false;
    buzzer_timer_elapsed(&core->buzzer);
    TEST_ASSERT_FALSE(high);
}

TEST_CASE("disabled playback does not suppress measurements", "[buzzer]") {
    runtime_core_t core;
    init(&core);
    core.buzzer_config.enabled = false;
    send_sample(&core, true, 10.9f, 1);
    send_sample(&core, false, 10.9f, 2);
    TEST_ASSERT_FALSE(high);
    TEST_ASSERT_TRUE(core.warning.low_pending);
}

TEST_CASE("thermal press selects normal or combined duration", "[buzzer]") {
    runtime_core_t core;
    init(&core);
    send_sample(&core, true, 12, 1);
    TEST_ASSERT_EQUAL(500, core.buzzer.on_ms);
    finish(&core);
    send_sample(&core, true, 10.9f, 1000000);
    TEST_ASSERT_EQUAL(1500, core.buzzer.on_ms);
}

TEST_CASE("low voltage alerts once after more than ten seconds", "[buzzer]") {
    runtime_core_t core;
    init(&core);
    send_sample(&core, false, 10, 1);
    send_sample(&core, false, 10, 10000001);
    TEST_ASSERT_FALSE(high);
    send_sample(&core, false, 10, 10000002);
    TEST_ASSERT_EQUAL(1000, core.buzzer.on_ms);
    finish(&core);
    send_sample(&core, false, 10, 20000000);
    TEST_ASSERT_FALSE(high);
}

TEST_CASE("invalid voltage interrupts the warning timer", "[buzzer]") {
    runtime_core_t core;
    init(&core);
    send_sample(&core, false, 10, 1);
    send_sample(&core, false, NAN, 9000000);
    send_sample(&core, false, 10, 11000000);
    TEST_ASSERT_FALSE(high);
    send_sample(&core, false, 10, 22000000);
    TEST_ASSERT_TRUE(high);
}

TEST_CASE("combined cue consumes simultaneous warning without replay", "[buzzer]") {
    runtime_core_t core;
    init(&core);
    send_sample(&core, false, 10, 1);
    send_sample(&core, true, 10, 11000000);
    send_sample(&core, false, 10, 11000001);
    TEST_ASSERT_EQUAL(1500, core.buzzer.on_ms);
    finish(&core);
    send_sample(&core, false, 10, 14000000);
    TEST_ASSERT_FALSE(high);
}

TEST_CASE("changing voltage threshold restarts warning interval", "[buzzer]") {
    runtime_core_t core;
    init(&core);
    send_sample(&core, false, 10, 1);
    core.buzzer_config.threshold_mv = 12000;
    core.buzzer_config.low_delay_s = 2;
    send_sample(&core, false, 10, 11000000);
    TEST_ASSERT_FALSE(high);
    send_sample(&core, false, 10, 14000000);
    TEST_ASSERT_TRUE(high);
}
