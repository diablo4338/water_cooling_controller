idf_component_register(
    SRCS "ina226.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_i2c freertos i2c_bus log
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_INFO)
