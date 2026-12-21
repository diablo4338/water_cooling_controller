#include "settings_store.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "nvs.h"

#define SETTINGS_NAMESPACE "runtime_cfg"
#define SETTINGS_KEY "values"

// One NVS replacement per save. Each entry is an ID and a little-endian u32.
// Never serialize native structs, padding, BLE offsets or an expected field count.
static const uint8_t signature[] = {'C', 'F', 'G', 0};
enum { ENTRY_SIZE = 5, CAPACITY = sizeof(signature) + 256 * ENTRY_SIZE };

static size_t find_id(const stored_setting_t *fields, size_t count, uint8_t id) {
    for (size_t i = 0; i < count; ++i)
        if (fields[i].id == id) return i;
    return count;
}

static esp_err_t read_record(nvs_handle_t handle, uint8_t *record, size_t *length) {
    *length = CAPACITY;
    esp_err_t err = nvs_get_blob(handle, SETTINGS_KEY, record, length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        *length = 0;
        return ESP_OK;
    }
    if (err != ESP_OK) return err;
    if (*length < sizeof(signature) || memcmp(record, signature, sizeof(signature)) ||
        (*length - sizeof(signature)) % ENTRY_SIZE != 0) {
        *length = 0;
    }
    return ESP_OK;
}

esp_err_t settings_store_read(stored_setting_t *fields, size_t count) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    uint8_t *record = malloc(CAPACITY);
    size_t length = 0;
    err = record ? read_record(handle, record, &length) : ESP_ERR_NO_MEM;
    nvs_close(handle);
    if (err == ESP_OK) {
        for (size_t pos = sizeof(signature); pos < length; pos += ENTRY_SIZE) {
            size_t i = find_id(fields, count, record[pos]);
            if (i == count) continue;
            uint32_t value = 0;
            for (unsigned j = 0; j < 4; ++j)
                value |= (uint32_t)record[pos + 1 + j] << (8 * j);
            fields[i].value = value;
        }
    }
    free(record);
    return err;
}

esp_err_t settings_store_write(const stored_setting_t *fields, size_t count) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    uint8_t *record = malloc(CAPACITY);
    size_t length = 0;
    err = record ? read_record(handle, record, &length) : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        memcpy(record, signature, sizeof(signature));
        size_t end = sizeof(signature);
        for (size_t pos = end; pos < length; pos += ENTRY_SIZE) {
            if (find_id(fields, count, record[pos]) != count) continue;
            memmove(record + end, record + pos, ENTRY_SIZE);
            end += ENTRY_SIZE;
        }
        if (count > (CAPACITY - end) / ENTRY_SIZE) {
            err = ESP_ERR_INVALID_SIZE;
        } else {
            for (size_t i = 0; i < count; ++i) {
                record[end++] = fields[i].id;
                for (unsigned j = 0; j < 4; ++j)
                    record[end++] = (uint8_t)(fields[i].value >> (8 * j));
            }
            err = nvs_set_blob(handle, SETTINGS_KEY, record, end);
        }
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    free(record);
    nvs_close(handle);
    return err;
}

esp_err_t settings_store_reset(void) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_erase_key(handle, SETTINGS_KEY);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}
