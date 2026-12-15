#ifndef RUNTIME_COMMANDS_H
#define RUNTIME_COMMANDS_H

#include <stdbool.h>
#include <stdint.h>

#include "runtime_events.h"

/* Matches NimBLE's BLE_HS_FOREVER sentinel for GAP advertising duration. */
#define RUNTIME_BLE_ADVERTISING_FOREVER_MS ((uint32_t)INT32_MAX)

typedef enum {
    RCMD_NONE = 0,
    RCMD_LOAD_OUTPUT_ON,
    RCMD_LOAD_OUTPUT_OFF,
    RCMD_INA_REQUEST,
    RCMD_START_MEASURE_TIMEOUT,
    RCMD_CANCEL_MEASURE_TIMEOUT,
    RCMD_BLE_START,
    RCMD_BLE_START_ADVERTISING,
    RCMD_BLE_REFRESH_ADVERTISING,
    RCMD_BLE_DISCONNECT,
    RCMD_ENTER_DEEP_SLEEP,
    RCMD_LOAD_OUTPUT_VERIFY,
    RCMD_BLE_STOP,
    RCMD_LOAD_OUTPUT_RESTORE_ON,
} runtime_command_kind_t;

typedef struct {
    runtime_command_kind_t kind;
    uint32_t operation_id;
    uint32_t request_id;
    measure_context_t context;
    uint32_t duration_ms;
    uint16_t conn_handle;
    bool bool_value;
    bool allow_auto_pair;       /* RCMD_BLE_START only */
} runtime_command_t;

#define RUNTIME_COMMAND_MAX 12

typedef struct {
    runtime_command_t items[RUNTIME_COMMAND_MAX];
    uint8_t count;
} runtime_command_list_t;

static inline void runtime_command_list_init(runtime_command_list_t *list) {
    list->count = 0;
}

static inline bool runtime_command_list_push(runtime_command_list_t *list,
                                             const runtime_command_t *command) {
    if (!list || !command || list->count >= RUNTIME_COMMAND_MAX) return false;
    list->items[list->count++] = *command;
    return true;
}

static inline runtime_command_t runtime_command_make(runtime_command_kind_t kind,
                                                     uint32_t operation_id) {
    runtime_command_t command = {0};
    command.kind = kind;
    command.operation_id = operation_id;
    return command;
}

#endif
