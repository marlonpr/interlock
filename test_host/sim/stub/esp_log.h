#pragma once
#ifdef __cplusplus
extern "C" {
#endif
void sim_log(char level, const char* tag, const char* format, ...);
#ifdef __cplusplus
}
#endif
#define ESP_LOGI(tag, format, ...) sim_log('I', tag, format, ##__VA_ARGS__)
#define ESP_LOGW(tag, format, ...) sim_log('W', tag, format, ##__VA_ARGS__)
#define ESP_LOGE(tag, format, ...) sim_log('E', tag, format, ##__VA_ARGS__)
