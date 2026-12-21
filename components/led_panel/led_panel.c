#include "led_panel.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_task_wdt.h"
#include "freertos/semphr.h"
#include "soc/gpio_struct.h"  // for GPIO register access
#include "esp_err.h"

// Each PWM plane stores packed RGB bits, with two complete framebuffers.
static uint8_t fbA[COLOR_DEPTH][PHY_HEIGHT][PHY_WIDTH];
static uint8_t fbB[COLOR_DEPTH][PHY_HEIGHT][PHY_WIDTH];
static uint8_t (*front_planes[COLOR_DEPTH])[PHY_WIDTH];
static uint8_t (*back_planes[COLOR_DEPTH])[PHY_WIDTH];
static StaticSemaphore_t frame_request_storage;
static StaticSemaphore_t frame_presented_storage;
static SemaphoreHandle_t frame_request;
static SemaphoreHandle_t frame_presented;
static volatile bool refresh_wdt_watched = false; // set by refresh_task before its first frame

// Gamma corrected values for 3-bit PWM (0..7)
const uint8_t gamma_table[256] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
    2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,
    2,2,2,2,2,2,2,2,3,3,3,3,3,3,3,3,
    3,3,3,3,3,3,3,3,4,4,4,4,4,4,4,4,
    4,4,4,4,5,5,5,5,5,5,5,5,6,6,6,6,
    6,6,6,6,7,7,7,7,7,7,7,7,7,7,7,7,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7
};

static volatile uint8_t global_brightness = 100;  // Startup brightness at the configured maximum.

// Initialize OE PWM
void init_oe_pwm(void)
{
    ledc_timer_config_t timer_conf = {
        .speed_mode      = OE_SPEED_MODE,
        .duty_resolution = OE_DUTY_RES,
        .timer_num       = LEDC_TIMER_0,
        .freq_hz         = OE_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_conf));

    ledc_channel_config_t chan_conf = {
        .speed_mode     = OE_SPEED_MODE,
        .channel        = OE_CHANNEL,
        .timer_sel      = LEDC_TIMER_0,
        .intr_type      = LEDC_INTR_DISABLE,
        .gpio_num       = PIN_OE,
        .duty           = 0,               // start OFF
        .hpoint         = 0,
        .flags = {
            .output_invert = 1             // invert OE
        }
    };
    ESP_ERROR_CHECK(ledc_channel_config(&chan_conf));
}

// Update OE duty according to global brightness (0-100%)
static void update_oe_duty(void)
{
    uint32_t duty = (global_brightness * OE_MAX_DUTY) / 100; // scale 0..100 -> 0..63
    ESP_ERROR_CHECK(ledc_set_duty(OE_SPEED_MODE, OE_CHANNEL, duty));
    ESP_ERROR_CHECK(ledc_update_duty(OE_SPEED_MODE, OE_CHANNEL));
}

// Set brightness as percentage (0-100)
void set_global_brightness(uint8_t percent)
{
    if (percent > 100) percent = 100;
    global_brightness = percent;
    update_oe_duty();
}
//--------------------------------------------------------------------------------------------------------------

void init_planes(void) {
    memset(fbA, 0, sizeof(fbA));
    memset(fbB, 0, sizeof(fbB));
    for (int p = 0; p < COLOR_DEPTH; ++p) {
        front_planes[p] = fbA[p];
        back_planes [p] = fbB[p];
    }
    frame_request = xSemaphoreCreateBinaryStatic(&frame_request_storage);
    frame_presented = xSemaphoreCreateBinaryStatic(&frame_presented_storage);
}



// ------------ Pins init -------------
void init_pins(void) {
    uint64_t mask = (1ULL<<PIN_R1) | (1ULL<<PIN_G1) | (1ULL<<PIN_B1)
                  | (1ULL<<PIN_R2) | (1ULL<<PIN_G2) | (1ULL<<PIN_B2)
                  | (1ULL<<PIN_A)  | (1ULL<<PIN_B)  | (1ULL<<PIN_C)
                  | (1ULL<<PIN_CLK)| (1ULL<<PIN_LAT);

    gpio_config_t io_conf = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_OUTPUT,
        .pull_down_en = 0,
        .pull_up_en = 0,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_conf);

    //gpio_set_level(PIN_OE, 1);
    gpio_set_level(PIN_LAT, 0);
    gpio_set_level(PIN_CLK, 0);
}

bool led_panel_refresh_watched(void) {
    return refresh_wdt_watched;
}

void clear_back_buffer(void) {
    for (int p = 0; p < COLOR_DEPTH; ++p) {
        memset(back_planes[p], 0, PHY_HEIGHT * PHY_WIDTH);
    }
}

void swap_buffers(void) {
    xSemaphoreGive(frame_request);
    xSemaphoreTake(frame_presented, portMAX_DELAY);
}

static void present_pending_frame(void) {
    if (xSemaphoreTake(frame_request, 0) != pdTRUE) return;

    for (int p = 0; p < COLOR_DEPTH; ++p) {
        uint8_t (*tmp)[PHY_WIDTH] = front_planes[p];
        front_planes[p] = back_planes[p];
        back_planes[p]  = tmp;
    }
    // The drawing task may now reuse the old front buffer.
    xSemaphoreGive(frame_presented);
}

// ------------ Virtual->Physical mapping set_pixel -------------
//
// HUB75 order is front top, front bottom, rear top, rear bottom. The first
// pixels shifted travel to the last panel, so its virtual rows are stored first.
//
void set_pixel(int x, int y, int r8, int g8, int b8) {
    if ((unsigned)x >= (unsigned)VIRT_WIDTH || (unsigned)y >= (unsigned)VIRT_HEIGHT) return;

    int panel_col       = x / PANEL_WIDTH;
    int panel_row       = y / PANEL_HEIGHT;
    int phys_panel_idx  = (N_VER - 1 - panel_row) * N_HOR + panel_col;
    int local_x         = x % PANEL_WIDTH;
    int local_y         = y % PANEL_HEIGHT;
    int phys_x          = phys_panel_idx * PANEL_WIDTH + local_x;
    int phys_y          = local_y;
    if ((unsigned)phys_x >= (unsigned)PHY_WIDTH || (unsigned)phys_y >= (unsigned)PHY_HEIGHT) return;

	// New gamma corrected:
	uint8_t rQ = gamma_table[r8];
	uint8_t gQ = gamma_table[g8];
	uint8_t bQ = gamma_table[b8];

    // Write each plane bit into the plane buffers
    for (int plane = 0; plane < COLOR_DEPTH; ++plane) {
        uint8_t v =
            (((rQ >> plane) & 1) ? 0x01 : 0) |
            (((gQ >> plane) & 1) ? 0x02 : 0) |
            (((bQ >> plane) & 1) ? 0x04 : 0);
        back_planes[plane][phys_y][phys_x] = v;
    }
}

void fill_rect(int x, int y, int width, int height, int r, int g, int b) {
    for (int row = y; row < y + height; ++row) {
        for (int col = x; col < x + width; ++col) {
            set_pixel(col, row, r, g, b);
        }
    }
}

// ------------ HUB75 refresh task (1/8 scan for 32px panels) -------------
//
// Keeps your column-scanning logic pattern: total_cols = PANEL_WIDTH * PHYS_PANELS * 2
// panel_index  = col / PANEL_WIDTH  -> 0..(2*PHYS_PANELS-1)
// panel_in_row = panel_index / 2     (which physical panel in the chain)
// y1 = (panel_index % 2) ? row : row + scan_rows
// y2 = y1 + 2*scan_rows
//
void refresh_task(void *arg) {
    (void)arg;
    const int scan_rows  = PANEL_HEIGHT / 4;              // e.g., 8 for 32px
    const int total_cols = PANEL_WIDTH * PHYS_PANELS * 2; // two halves

    // Watched by the task watchdog: if this loop stalls, the board reboots.
    // It never yields, so the watchdog must not check IDLE on CPU0.
    const bool wdt_active = esp_task_wdt_add(NULL) == ESP_OK;
    refresh_wdt_watched = wdt_active;
    if (!wdt_active) {
        ESP_LOGE("led_panel", "refresh_task is not watched by the task watchdog");
    }

    while (1) {
        present_pending_frame();
        if (wdt_active) {
            esp_task_wdt_reset();
        }
        for (int plane = 0; plane < COLOR_DEPTH; ++plane) {
            int weight = 1 << plane; // binary weight for PWM

            for (int row = 0; row < scan_rows; row++) {

                // OE off while we change address / shift
				// Zero duty on the inverted OE output blanks the panel.
				ledc_set_duty(OE_SPEED_MODE, OE_CHANNEL, 0);
				ledc_update_duty(OE_SPEED_MODE, OE_CHANNEL);

                // Set row address ABC
                uint32_t set_mask = 0, clr_mask = 0;
                if (row & 0x01) set_mask |= BIT_A; else clr_mask |= BIT_A;
                if (row & 0x02) set_mask |= BIT_B; else clr_mask |= BIT_B;
                if (row & 0x04) set_mask |= BIT_C; else clr_mask |= BIT_C;
                GPIO.out_w1ts = set_mask;
                GPIO.out_w1tc = clr_mask;

                // Shift out all columns (exactly your logic)
                for (int col = 0; col < total_cols; col++) {
                    int panel_index    = col / PANEL_WIDTH;      // 0..(2*PHYS_PANELS-1)
                    int local_x        = col % PANEL_WIDTH;
                    int panel_in_chain = panel_index / 2;        // 0..(PHYS_PANELS-1)
                    int fb_x           = panel_in_chain * PANEL_WIDTH + local_x;

                    uint32_t set2 = 0, clr2 = 0;

                    // Upper/lower halves for this scan step
                    int y1 = (panel_index % 2) ? row : row + scan_rows;
                    int y2 = y1 + 2 * scan_rows;

                    uint8_t p1 = 0, p2 = 0;
                    if ((unsigned)fb_x < (unsigned)PHY_WIDTH) {
                        if ((unsigned)y1 < (unsigned)PHY_HEIGHT) p1 = front_planes[plane][y1][fb_x];
                        if ((unsigned)y2 < (unsigned)PHY_HEIGHT) p2 = front_planes[plane][y2][fb_x];
                    }

                    // Row 1 colors
                    if (p1 & 0x01) set2 |= BIT_R1; else clr2 |= BIT_R1;
                    if (p1 & 0x02) set2 |= BIT_G1; else clr2 |= BIT_G1;
                    if (p1 & 0x04) set2 |= BIT_B1; else clr2 |= BIT_B1;

                    // Row 2 colors
                    if (p2 & 0x01) set2 |= BIT_R2; else clr2 |= BIT_R2;
                    if (p2 & 0x02) set2 |= BIT_G2; else clr2 |= BIT_G2;
                    if (p2 & 0x04) set2 |= BIT_B2; else clr2 |= BIT_B2;

                    GPIO.out_w1ts = set2;
                    GPIO.out_w1tc = clr2;

                    // Clock
                    GPIO.out_w1ts = BIT_CLK;
                    GPIO.out_w1tc = BIT_CLK;
                }

                // Latch
                GPIO.out_w1ts = BIT_LAT;
                GPIO.out_w1tc = BIT_LAT;

				// Enable the latched row at the configured brightness.
				update_oe_duty();

                for (int t = 0; t < weight; ++t) { // Enable for weighted time slice
                    esp_rom_delay_us(BASE_US);    // very short unit, e.g. 20 µs
                }
            }
        }
    }
}

// set_pixel(x, y, r, g, b) is your existing function
// VIRT_WIDTH, VIRT_HEIGHT are the virtual drawing dimensions

// ----------------- Draw a single character -----------------
void draw_char(int x, int y, char c, int r, int g, int b) {
    if (c < 32 || c > 126) c = '?';  // fallback
    int index = c - 32;

    for (int row = 0; row < FONT_HEIGHT_7; row++) {
        for (int col = 0; col < FONT_WIDTH_7; col++) {
            if (font64x64[index][row][col]) {
                int px = x + col;
                int py = y + row;
                if (px >= 0 && px < VIRT_WIDTH && py >= 0 && py < VIRT_HEIGHT) {
                    set_pixel(px, py, r, g, b);
                }
            }
        }
    }
}

// ----------------- Draw a string with 1-pixel spacing -----------------
void draw_text(int x, int y, const char *text, int r, int g, int b) {
    int cursor_x = x;
    while (*text) {
        draw_char(cursor_x, y, *text, r, g, b);
        cursor_x += FONT_WIDTH_7 + 1;  // advance cursor by font width + 1 pixel spacing
        text++;
    }
}















// ----------------- Draw a single character -----------------
void draw_char_3(int x, int y, char c, int r, int g, int b) {
    if (c < 32 || c > 126) c = '?';  // fallback
    int index = c - 32;

    for (int row = 0; row < FONT_HEIGHT; row++) {
        for (int col = 0; col < FONT_WIDTH; col++) {
            if (font6x16[index][row][col]) {
                int px = x + col;
                int py = y + row;
                if (px >= 0 && px < VIRT_WIDTH/2 && py >= 0 && py < VIRT_HEIGHT) {
                    set_pixel(px, py, r, g, b);
                }
            }
        }
    }
}





// ----------------- Draw a string with 1-pixel spacing -----------------
void draw_text_3(int x, int y, const char *text, int r, int g, int b) {
    int cursor_x = x;
    while (*text) {
        draw_char_3(cursor_x, y, *text, r, g, b);
        cursor_x += FONT_WIDTH + 1;  // advance cursor by font width + 1 pixel spacing
        text++;
    }
}









































// Draws RGB logo from 1D bitmap
void draw_bitmap_rgb(int x0, int y0, const uint32_t *bmp, int w, int h) {
    int idx = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t c = bmp[idx++];
            uint8_t r = (c >> 16) & 0xFF;
            uint8_t g = (c >> 8)  & 0xFF;
            uint8_t b = c & 0xFF;
            set_pixel(x0 + x, y0 + y, r, g, b);
        }
    }
}





















//-------------------------/-------------------------/-------------------------/-------------------------/-------------------------/-------------------------/-------------------------





// ----------------- Draw a single character -----------------
void draw_char_2(int x, int y, char c, int r, int g, int b) {
    if (c < 32 || c > 126) c = '?';  // fallback
    int index = c - 32;

    for (int row = 0; row < FONT_HEIGHT_2; row++) {
        for (int col = 0; col < FONT_WIDTH_2; col++) {
            if (font12x16[index][row][col]) {
                int px = x + col;
                int py = y + row;
                if (px >= 0 && px < VIRT_WIDTH && py >= 0 && py < VIRT_HEIGHT) {
                    set_pixel(px, py, r, g, b);
                }
            }
        }
    }
}

// ----------------- Draw a string with 1-pixel spacing -----------------
void draw_text_2(int x, int y, const char *text, int r, int g, int b) {
    int cursor_x = x;
    while (*text) {
        draw_char_2(cursor_x, y, *text, r, g, b);
        cursor_x += FONT_WIDTH_2 + 1;  // advance cursor by font width + 1 pixel spacing
        text++;
    }
}












// ----------------- Draw a single character -----------------
void draw_char_4(int x, int y, char c, int r, int g, int b) {
    if (c < 32 || c > 126) c = '?';  // fallback
    int index = c - 32;

    for (int row = 0; row < FONT_HEIGHT_4; row++) {
        for (int col = 0; col < FONT_WIDTH_4; col++) {
            if (font20x30[index][row][col]) {
                int px = x + col;
                int py = y + row;
                if (px >= 0 && px < VIRT_WIDTH && py >= 0 && py < VIRT_HEIGHT) {
                    set_pixel(px, py, r, g, b);
                }
            }
        }
    }
}

// ----------------- Draw a string with 1-pixel spacing -----------------
void draw_text_4(int x, int y, const char *text, int r, int g, int b) {
    int cursor_x = x;
    while (*text) {
        draw_char_4(cursor_x, y, *text, r, g, b);
        cursor_x += FONT_WIDTH_4 + 1;  // advance cursor by font width + 1 pixel spacing
        text++;
    }
}























/*
// ----------------- Scroll text horizontally (improved) -----------------
void scroll_text_2(const char *text, int y, int r, int g, int b, int speed_ms) {
    int len = strlen(text);
    int text_width = len * (FONT_WIDTH_2 + 1); // include spacing

    // Precompute virtual width including the panel width
    int total_scroll = text_width + VIRT_WIDTH;

    // For each frame
    for (int scroll_x = 0; scroll_x < total_scroll + 1; scroll_x++) {

        // Draw only visible area
        for (int plane = 0; plane < COLOR_DEPTH; plane++) {
            // Optionally zero only the part that will change
            memset(back_planes[plane], 0, PHY_HEIGHT * PHY_WIDTH);
        }

        int cursor_x = VIRT_WIDTH - scroll_x;
        const char *p = text;
        while (*p) {
            draw_char_2(cursor_x, y, *p, r, g, b);
            cursor_x += FONT_WIDTH_2 + 1;
            p++;
        }

        swap_buffers();
		if (stop_flag) break;   // condition to exit early                     // atomic plane swap
        vTaskDelay(pdMS_TO_TICKS(speed_ms));
    }
}


*/





/*

// ----------------- Scroll text horizontally (improved) -----------------
void scroll_text(const char *text, int y, int r, int g, int b, int speed_ms) {
    int len = strlen(text);
    int text_width = len * (FONT_WIDTH + 1); // include spacing

    // Precompute virtual width including the panel width
    int total_scroll = text_width + VIRT_WIDTH;

    // For each frame
    for (int scroll_x = 0; scroll_x < total_scroll; scroll_x++) {

        // Draw only visible area
        for (int plane = 0; plane < COLOR_DEPTH; plane++) {
            // Optionally zero only the part that will change
            memset(back_planes[plane], 0, PHY_HEIGHT * PHY_WIDTH);
        }

        int cursor_x = VIRT_WIDTH - scroll_x;
        const char *p = text;
        while (*p) {
            draw_char(cursor_x, y, *p, r, g, b);
            cursor_x += FONT_WIDTH + 1;
            p++;
        }

        swap_buffers();
		if (stop_flag) break;   // condition to exit early                     // atomic plane swap
        vTaskDelay(pdMS_TO_TICKS(speed_ms));
    }
}

*/