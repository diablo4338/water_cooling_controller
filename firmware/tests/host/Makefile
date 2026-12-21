CC ?= cc
CFLAGS ?= -std=c11 -O2 -g
CFLAGS += -Wall -Wextra -Werror -Wno-unused-parameter -UNDEBUG
LDFLAGS ?=
LDLIBS += -lm

CONTROL_DIR := ../../src/ble_protocol/control
APP_DIR := ../../src/ble_protocol/app
CPPFLAGS += -Istubs -I$(CONTROL_DIR) -I../../src/ble_protocol/app -I../../src/ble_protocol/ble -I../../src/ble_protocol/hw -I../../src/metrics

SOURCES := \
	test_runtime_fsm.c \
	$(CONTROL_DIR)/runtime_events.c \
	$(CONTROL_DIR)/load_fsm.c \
	$(CONTROL_DIR)/buzzer_fsm.c \
	$(CONTROL_DIR)/ble_fsm.c \
	$(CONTROL_DIR)/power_manager.c \
	$(CONTROL_DIR)/charging_monitor.c \
	$(CONTROL_DIR)/runtime_core.c \
	$(CONTROL_DIR)/load_state.c

TARGET := test_runtime_fsm
EVENT_BUS_TARGET := test_event_bus
INA226_TARGET := test_ina226
BLE_LIFECYCLE_TARGET := test_ble_lifecycle
ACTION_EXECUTOR_TARGET := test_action_executor
BUZZER_INIT_TARGET := test_buzzer_init
BOOT_TARGET := test_boot
REED_DETECTOR_TARGET := test_reed_detector
LOAD_CHARGING_TARGET := test_load_charging
RUNTIME_CONFIG_TARGET := test_runtime_config

.DEFAULT_GOAL := all
.PHONY: all test clean

$(BOOT_TARGET) $(INA226_TARGET): ../../src/i2c_bus/shared_i2c_bus.h $(CONTROL_DIR)/pair_button.h ../../src/ble_protocol/hw/aux_outputs.h
$(BOOT_TARGET): ../../src/ble_protocol/hw/ntc_conversion.h
$(BOOT_TARGET) $(INA226_TARGET) $(BUZZER_INIT_TARGET) $(ACTION_EXECUTOR_TARGET): ../../src/ble_protocol/hw/board_config.h

all: test_charging_monitor $(TARGET) $(EVENT_BUS_TARGET) $(BLE_LIFECYCLE_TARGET) $(ACTION_EXECUTOR_TARGET) $(BUZZER_INIT_TARGET) $(BOOT_TARGET) $(REED_DETECTOR_TARGET) $(LOAD_CHARGING_TARGET) $(RUNTIME_CONFIG_TARGET)

$(TARGET): $(SOURCES) $(wildcard $(CONTROL_DIR)/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(SOURCES) $(LDLIBS)

test: $(TARGET) test_charging_monitor
	./test_charging_monitor
	./$(TARGET)
	$(MAKE) $(BLE_LIFECYCLE_TARGET)
	./$(BLE_LIFECYCLE_TARGET)
	$(MAKE) $(EVENT_BUS_TARGET)
	./$(EVENT_BUS_TARGET)
	$(MAKE) $(INA226_TARGET)
	./$(INA226_TARGET)
	./$(INA226_TARGET) sleep
	./$(INA226_TARGET) runtime
	$(MAKE) $(ACTION_EXECUTOR_TARGET)
	./$(ACTION_EXECUTOR_TARGET)
	$(MAKE) $(BUZZER_INIT_TARGET)
	./$(BUZZER_INIT_TARGET)
	$(MAKE) $(BOOT_TARGET)
	./$(BOOT_TARGET)
	$(MAKE) $(REED_DETECTOR_TARGET)
	./$(REED_DETECTOR_TARGET)
	$(MAKE) $(LOAD_CHARGING_TARGET)
	./$(LOAD_CHARGING_TARGET)
	$(MAKE) $(RUNTIME_CONFIG_TARGET)
	./$(RUNTIME_CONFIG_TARGET)

$(REED_DETECTOR_TARGET): test_reed_detector.c $(CONTROL_DIR)/reed_detector.c $(CONTROL_DIR)/reed_detector.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ test_reed_detector.c $(CONTROL_DIR)/reed_detector.c $(LDLIBS)

$(LOAD_CHARGING_TARGET): test_load_charging.c $(CONTROL_DIR)/runtime_events.c $(CONTROL_DIR)/load_fsm.c $(CONTROL_DIR)/power_manager.c $(wildcard $(CONTROL_DIR)/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ test_load_charging.c $(CONTROL_DIR)/runtime_events.c $(CONTROL_DIR)/load_fsm.c $(CONTROL_DIR)/power_manager.c $(LDLIBS)

$(RUNTIME_CONFIG_TARGET): test_runtime_config.c $(CONTROL_DIR)/runtime_config.c $(CONTROL_DIR)/settings_store.c $(CONTROL_DIR)/settings_store.h $(CONTROL_DIR)/runtime_config.h stubs/nvs.h stubs/freertos/portmacro.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ test_runtime_config.c $(CONTROL_DIR)/runtime_config.c $(CONTROL_DIR)/settings_store.c $(LDLIBS)

$(BLE_LIFECYCLE_TARGET): test_ble_lifecycle.c $(filter-out test_runtime_fsm.c,$(SOURCES)) $(wildcard $(CONTROL_DIR)/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(EVENT_BUS_TARGET): test_event_bus.c ../../src/ble_protocol/app/event_bus.c $(filter-out test_runtime_fsm.c,$(SOURCES))
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(INA226_TARGET): test_ina226.c test_sleep.c ../../src/metrics/ina226.c ../../src/metrics/ina226.h $(APP_DIR)/load_runtime.c $(CONTROL_DIR)/load_fsm.c $(CONTROL_DIR)/power_manager.c $(CONTROL_DIR)/buzzer_fsm.c $(CONTROL_DIR)/runtime_events.c
	$(CC) $(CPPFLAGS) -I../../src/ble_protocol/pairing $(CFLAGS) -ffunction-sections -fdata-sections $(LDFLAGS) -Wl,--gc-sections,--wrap=gettimeofday -o $@ $(filter-out $(APP_DIR)/load_runtime.c,$(filter %.c,$^)) $(LDLIBS)

$(ACTION_EXECUTOR_TARGET): test_action_executor.c ../../src/ble_protocol/app/action_executor.c ../../src/ble_protocol/hw/load_output.c $(CONTROL_DIR)/buzzer_fsm.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ test_action_executor.c ../../src/ble_protocol/hw/load_output.c $(CONTROL_DIR)/buzzer_fsm.c $(LDLIBS)

# Link the actual board adapter without pulling unrelated executor operations into this test.
$(BUZZER_INIT_TARGET): test_buzzer_init.c ../../src/ble_protocol/app/buzzer_init.h ../../src/ble_protocol/app/action_executor.c $(CONTROL_DIR)/buzzer_fsm.c $(CONTROL_DIR)/buzzer_fsm.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(LDFLAGS) -Wl,--gc-sections -o $@ $(filter %.c,$^) $(LDLIBS)

# Observe events dispatched by the real runtime task during boot.
$(BOOT_TARGET): test_boot.c $(APP_DIR)/main.c $(APP_DIR)/load_runtime.c $(APP_DIR)/boot_check.h $(CONTROL_DIR)/reed_detector.c $(filter-out test_runtime_fsm.c,$(SOURCES))
	$(CC) $(CPPFLAGS) -I../../src/ble_protocol/pairing $(CFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(LDFLAGS) -Wl,--gc-sections,--wrap=runtime_core_step -o $@ $(filter-out $(APP_DIR)/load_runtime.c,$(filter %.c,$^)) $(LDLIBS)

clean:
	rm -f test_charging_monitor $(TARGET) $(EVENT_BUS_TARGET) $(INA226_TARGET) $(BLE_LIFECYCLE_TARGET) $(ACTION_EXECUTOR_TARGET) $(BUZZER_INIT_TARGET) $(BOOT_TARGET) $(REED_DETECTOR_TARGET) $(LOAD_CHARGING_TARGET) $(RUNTIME_CONFIG_TARGET)

test_charging_monitor: test_charging_monitor.c $(CONTROL_DIR)/charging_monitor.c $(CONTROL_DIR)/charging_monitor.h $(CONTROL_DIR)/runtime_events.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)
