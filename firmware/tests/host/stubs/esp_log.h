#ifndef ESP_LOG_H
#define ESP_LOG_H

#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))

#define ESP_LOG_INFO 3
#define esp_log_level_set(tag, level) ((void)0)

#endif
