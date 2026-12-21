#pragma once
// Host stand-in for the panel API and the pins the interlock loop uses.
// The pins match components/led_panel/led_panel.h.
#include <stdint.h>
#include "driver/gpio.h"
#define VIRT_WIDTH 64
#define FACE_HEIGHT 64
#define VIRT_HEIGHT (2 * FACE_HEIGHT)
#define PIN_MENU    GPIO_NUM_0    // BOOT button
#define PIN_SIGA_IN GPIO_NUM_34
#define PIN_ALTO_IN GPIO_NUM_36
#ifdef __cplusplus
extern "C" {
#endif
void fill_rect(int x, int y, int width, int height, int r, int g, int b);
void swap_buffers(void);
bool led_panel_refresh_watched(void);
#ifdef __cplusplus
}
#endif
