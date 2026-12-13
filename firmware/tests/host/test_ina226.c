#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "ina226.h"
#include "shared_i2c_bus.h"

static uint64_t s_elapsed_ms;
static unsigned s_mask_reads;
static unsigned s_ready_poll;
static unsigned s_fail_mask_read;
static uint8_t s_fail_register;
static unsigned s_fail_register_count;
static unsigned s_reset_count;
static unsigned s_lock_count;
static unsigned s_transfer_count;
static uint16_t registers[8];
static unsigned config_writes, triggers, fail_transfer, corrupt_transfer;
static bool fail_lock, converting;
void test_runtime_sleep(void);
void sleep_config_read(void);
static bool runtime_test;

void vTaskDelay(TickType_t ticks) {
    s_elapsed_ms += ticks;
}

i2c_master_bus_handle_t shared_i2c_bus_get_handle(void) {
    return (i2c_master_bus_handle_t)1;
}

bool shared_i2c_bus_lock(TickType_t timeout_ticks) {
    ++s_lock_count;
    s_elapsed_ms += timeout_ticks;
    return !fail_lock;
}

void shared_i2c_bus_unlock(void) {}

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                    const i2c_device_config_t *config,
                                    i2c_master_dev_handle_t *device) {
    (void)bus;
    (void)config;
    *device = (i2c_master_dev_handle_t)1;
    return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device,
                              const uint8_t *data, size_t size,
                              int timeout_ms) {
    (void)device;
    assert(size == 3 && data[0] < 8);
    if (++s_transfer_count == fail_transfer) return ESP_FAIL;
    uint16_t value = ((uint16_t)data[1] << 8) | data[2];
    if (data[0] == REG_CONFIG) {
        ++config_writes;
        assert((value & 7) == 0 || value == 0x45FB);
        converting = value == 0x45FB;
        if (converting) {
            ++triggers;
            registers[REG_MASK_ENABLE] &= ~(1U << 3);
        }
    }
    registers[data[0]] = value;
    s_elapsed_ms += (uint64_t)timeout_ms;
    return ESP_OK;
}

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device,
                                      const uint8_t *write_data,
                                      size_t write_size, uint8_t *read_data,
                                      size_t read_size, int timeout_ms) {
    (void)device;
    (void)write_size;
    if (runtime_test && write_data[0] == REG_CONFIG) sleep_config_read();
    if (++s_transfer_count == fail_transfer) return ESP_FAIL;
    s_elapsed_ms += (uint64_t)timeout_ms;
    uint8_t reg = write_data[0];
    if (reg == REG_MASK_ENABLE) {
        ++s_mask_reads;
        if (s_mask_reads == s_fail_mask_read) return ESP_ERR_TIMEOUT;
        if (converting && s_ready_poll != 0U &&
            s_mask_reads == s_ready_poll + 1U) {
            converting = false;
            registers[REG_MASK_ENABLE] |= 1U << 3;
            registers[REG_BUS_VOLTAGE] = 1000 + triggers;
            registers[REG_CURRENT] = 200 + triggers;
        }
    }
    if (reg == s_fail_register && s_fail_register_count > 0U) {
        --s_fail_register_count;
        return ESP_ERR_TIMEOUT;
    }
    assert(reg < 8 && read_size == 2);
    uint16_t value = registers[reg];
    if (reg == REG_MASK_ENABLE) registers[reg] &= ~(1U << 3);
    if (s_transfer_count == corrupt_transfer) value ^= 0x0200;
    read_data[0] = value >> 8;
    read_data[1] = value;
    return ESP_OK;
}

esp_err_t i2c_master_bus_reset(i2c_master_bus_handle_t bus) {
    (void)bus;
    ++s_reset_count;
    s_elapsed_ms += 50U;
    return ESP_OK;
}

static void check_sample(bool reinit) {
    ina226_sample_t sample;
    unsigned before = s_transfer_count, prev = triggers;
    /* A stale ready bit must not cause the previous sample to be returned. */
    registers[REG_MASK_ENABLE] = 1U << 3;
    s_mask_reads = reinit ? 0 : 1;
    s_ready_poll = 2;
    assert(ina226_get_single_sample(&sample));
    assert(!ina226_has_error() && !converting && triggers == prev + 1);
    assert(registers[REG_CONFIG] == 0x45FB && registers[REG_CALIBRATION] == 2179);
    assert(sample.valid && sample.bus_raw == 1000 + triggers);
    assert(sample.current_raw == (int16_t)(200 + triggers));
    /* One trigger, two polls, two data reads. Only init adds 3 write/read pairs. */
    assert(s_transfer_count - before == (reinit ? 11U : 5U));
}

static void test_sleep_modes(void) {
    registers[REG_CONFIG] = 0x4127;
    assert(ina226_shutdown() == ESP_OK);
    assert(s_transfer_count == 3 && registers[REG_CONFIG] == 0x4120);
    assert(!triggers && !registers[REG_CALIBRATION]);
    assert(ina226_shutdown() == ESP_OK && s_transfer_count == 4 && config_writes == 1);
    assert(ina226_init() && registers[REG_CONFIG] == 0x45F8 && !triggers);
    check_sample(false);
    check_sample(false);
    assert(ina226_shutdown() == ESP_OK && registers[REG_CONFIG] == 0x45F8);
    check_sample(false);
    registers[REG_CONFIG] = 0x5ADC;
    assert(ina226_shutdown() == ESP_OK && registers[REG_CONFIG] == 0x5AD8);

    for (unsigned i = 1; i <= 3; ++i) {
        registers[REG_CONFIG] = 0x45FB;
        fail_transfer = s_transfer_count + i;
        assert(ina226_shutdown() == ESP_FAIL && s_transfer_count == fail_transfer);
        assert(ina226_has_error() && !s_reset_count);
        assert(ina226_shutdown() == ESP_OK && ina226_has_error());
        check_sample(true);
    }
    corrupt_transfer = s_transfer_count + 3;
    assert(ina226_shutdown() == ESP_FAIL && ina226_has_error());
    assert(s_transfer_count == corrupt_transfer);
    check_sample(true);
    fail_lock = true;
    unsigned before = s_transfer_count;
    assert(ina226_shutdown() == ESP_ERR_TIMEOUT && ina226_has_error());
    assert(s_transfer_count == before);
    fail_lock = false;
    registers[REG_CONFIG] = 0xC5FF;
    assert(ina226_shutdown() == ESP_ERR_INVALID_STATE && s_transfer_count == before + 1);
    assert(!s_reset_count);
    check_sample(true);
    puts("INA226 shutdown, triggered conversions and recovery passed");
}

void run_sleep_attempt(void (*attempt)(void), bool fail, unsigned expected_transfers) {
    unsigned before = s_transfer_count;
    if (fail) fail_transfer = before + 1;
    runtime_test = true;
    attempt();
    runtime_test = false;
    assert(s_transfer_count == before + expected_transfers);
    assert(ina226_has_error() == fail && !s_reset_count);
    if (expected_transfers && !fail) assert((registers[REG_CONFIG] & 7) == 0);
    check_sample(fail || !triggers);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "runtime")) {
        registers[REG_CONFIG] = 0x4127;
        test_runtime_sleep();
        return EXIT_SUCCESS;
    }
    if (argc == 2 && !strcmp(argv[1], "sleep")) {
        test_sleep_modes();
        return EXIT_SUCCESS;
    }
    ina226_sample_t sample;
    esp_err_t error = ESP_FAIL;

    s_ready_poll = 40U;
    s_fail_register = REG_CURRENT;
    s_fail_register_count = 1U;
    if (ina226_get_single_sample_ex(&sample, &error) ||
        error != ESP_ERR_TIMEOUT || s_elapsed_ms != 10450U ||
        s_reset_count != 1U) {
        fprintf(stderr, "first-use worst path was not bounded: err=%d time=%llu\n",
                error, (unsigned long long)s_elapsed_ms);
        return EXIT_FAILURE;
    }

    s_elapsed_ms = 0;
    s_mask_reads = 0;
    s_ready_poll = 40U;
    s_fail_register = 0;
    s_fail_register_count = 0;
    if (!ina226_get_single_sample_ex(&sample, &error) ||
        s_elapsed_ms != 10200U) {
        fprintf(stderr, "late-ready sample was not bounded: err=%d time=%llu\n",
                error, (unsigned long long)s_elapsed_ms);
        return EXIT_FAILURE;
    }

    s_elapsed_ms = 0;
    s_ready_poll = 0;
    s_mask_reads = 1U;
    if (ina226_get_single_sample_ex(&sample, &error) ||
        error != ESP_ERR_TIMEOUT || s_elapsed_ms > 8800U ||
        s_reset_count != 2U) {
        fprintf(stderr, "conversion timeout was not bounded: err=%d time=%llu\n",
                error, (unsigned long long)s_elapsed_ms);
        return EXIT_FAILURE;
    }

    s_elapsed_ms = 0;
    s_mask_reads = 0U;
    s_fail_mask_read = 2U;
    if (ina226_get_single_sample_ex(&sample, &error) ||
        error != ESP_ERR_TIMEOUT || s_elapsed_ms > 2000U ||
        s_reset_count != 3U) {
        fprintf(stderr, "I2C timeout was not returned: err=%d time=%llu\n",
                error, (unsigned long long)s_elapsed_ms);
        return EXIT_FAILURE;
    }
    puts("INA226 bounded-path tests passed (10.45 s worst expected execution)");
    return EXIT_SUCCESS;
}
