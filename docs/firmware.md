# Firmware

The ESP-IDF project lives under `firmware/`.

- Components: `firmware/src/ble_protocol`, `firmware/src/metrics`, `firmware/src/i2c_bus`
- Firmware tests: `firmware/tests/`
- Build entry: `firmware/CMakeLists.txt`
- Active config: `firmware/sdkconfig`

The [load controller](load_controller.md) retains its state in RTC memory.
The hardware driver in `firmware/src/ble_protocol/hw/ntc.c` reads the thermistor
on GPIO0 through ADC1_CH0. GPIO2 powers the divider during sampling.
The metrics component reads voltage and current from the INA226 over I²C.
