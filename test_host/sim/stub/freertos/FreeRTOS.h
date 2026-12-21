#pragma once
#include <stdint.h>
typedef uint32_t TickType_t;
typedef void* TaskHandle_t;
#define configTICK_RATE_HZ 100 /* CONFIG_FREERTOS_HZ in the project's sdkconfig */
#define pdMS_TO_TICKS(ms) ((TickType_t)(((uint64_t)(ms) * (uint64_t)configTICK_RATE_HZ) / (uint64_t)1000U))
