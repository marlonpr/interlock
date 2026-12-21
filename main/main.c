#include "ds18b20.h"
#include "esp_log_level.h"
#include "led_panel.h"
#include "ds3231.h"
#include "logo.h"
#include "siga_alto_interlock.h"
#include "freertos/queue.h"
#include "esp_timer.h"

#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "string.h"
#include "esp_log.h"

// What the drawing task runs.
typedef enum {
    APP_INTERLOCK, // moving SIGA/ALTO from the interlock contacts or, by menuconfig, a push button
    APP_SELF_TEST, // panel test patterns
} app_mode_t;
static const app_mode_t APP_MODE = APP_INTERLOCK;
bool stop_flag = false;
int lastSwitch = -1;
bool showLogo1 = true;


// At top of file (global)

typedef struct {
    char text[64];
    float x;       // <- float instead of int for subpixel precision
    int y;
    uint8_t r, g, b;
    bool active;
    TickType_t last_tick;
    int speed_px_per_sec;
} scroll_state_t;

static scroll_state_t scroll_state = {0};

void scroll_start(const char *text, int y,
                  uint8_t r, uint8_t g, uint8_t b,
                  int speed_px_per_sec) {
    strncpy(scroll_state.text, text, sizeof(scroll_state.text) - 1);
    scroll_state.text[sizeof(scroll_state.text) - 1] = '\0';
    scroll_state.x = 14.0f;  // start as float
    scroll_state.y = y;
    scroll_state.r = r;
    scroll_state.g = g;
    scroll_state.b = b;
    scroll_state.speed_px_per_sec = speed_px_per_sec;
    scroll_state.active = true;
    scroll_state.last_tick = xTaskGetTickCount();
}


// Update scroll (call often)
void scroll_update(void) {
    if (!scroll_state.active) return;

    TickType_t now = xTaskGetTickCount();
    TickType_t elapsed_ms = (now - scroll_state.last_tick) * portTICK_PERIOD_MS;

    if (elapsed_ms > 0) {
        float delta = (scroll_state.speed_px_per_sec * elapsed_ms) / 1000.0f;
        scroll_state.x -= delta;  // smooth subpixel step
        scroll_state.last_tick = now;
    }

    // draw at integer position
    int draw_x = (int)scroll_state.x;
    draw_text_3(draw_x, scroll_state.y,
              scroll_state.text,
              scroll_state.r, scroll_state.g, scroll_state.b);

    int text_width = strlen(scroll_state.text) * FONT_WIDTH;
    if (draw_x + text_width - 15 < 0) 
    {
        //scroll_state.x = 23.0f;
        scroll_state.active = false;
    }
}





	
void present_frame(int delay_ms)
{
    swap_buffers();                     // show what we just drew
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    clear_back_buffer();                // prepare next frame
}	


void fill_screen(int r, int g, int b) {
    fill_rect(0, 0, VIRT_WIDTH, VIRT_HEIGHT, r, g, b);
}
	
	
void test_rgb()
{
    fill_screen(255,0,0);
    present_frame(3000);

    fill_screen(0,255,0);
    present_frame(3000);

    fill_screen(0,0,255);
    present_frame(3000);

    fill_screen(255,255,255);
    present_frame(3000);
}	
	


void test_pixel_walk()
{
    clear_back_buffer();
	
	swap_buffers();                     // show what we just drew
	
	clear_back_buffer();



    for(int y=0;y<VIRT_HEIGHT;y++)
    for(int x=0;x<VIRT_WIDTH;x++)
    {
        set_pixel(x,y,255,255,255);
        swap_buffers();
		vTaskDelay(pdMS_TO_TICKS(10));
    }
	fill_screen(255,255,255);
	present_frame(5000);
}
void test_rows()
{
    for(int y=0;y<VIRT_HEIGHT;y++)
    {
        for(int x=0;x<VIRT_WIDTH;x++)
            set_pixel(x,y,255,255,255);

        present_frame(60);
    }
}


void test_columns()
{
    for(int x=0;x<VIRT_WIDTH;x++)
    {
        for(int y=0;y<VIRT_HEIGHT;y++)
            set_pixel(x,y,255,255,255);

        present_frame(20);
    }
}



	

void panel_self_test()
{
    while(1)
    {
        test_rgb();
        test_rows();
        test_columns();
        test_pixel_walk();
    }
}	
	






void draw_signal_task(void *arg)
{
    (void)arg;
    switch (APP_MODE) {
    case APP_INTERLOCK:
        run_siga_alto_interlock();
        break;
    case APP_SELF_TEST:
        panel_self_test();
        break;
    }
    vTaskDelete(NULL); // the modes above never return
}





/*
while (1) 
{
    clear_back_buffer();
	            

	//draw_text_2(0, 8, "HELLO", 255, 100, 0);  // temp in green
	
	draw_bitmap_rgb(0,0,logo_bitmap, LOGO_WIDTH, LOGO_HEIGHT);

	
    swap_buffers();


    vTaskDelay(pdMS_TO_TICKS(100));
}	
*/






// ---------------- example usage in app_main ----------------
void app_main(void)
{
    init_pins();
    init_oe_pwm();
    init_planes();

    TaskHandle_t refresh_handle = NULL;
    if (xTaskCreatePinnedToCore(refresh_task, "refresh_task", 2048, NULL, 1, &refresh_handle, 0) != pdPASS) {
        ESP_LOGE("P5_TEST", "Could not start the panel refresh task");
        return;
    }
    if (xTaskCreatePinnedToCore(draw_signal_task, "Draw_signal_Task", 4096, NULL, 1, NULL, 1) != pdPASS) {
        vTaskDelete(refresh_handle);
        ESP_LOGE("P5_TEST", "Could not start the drawing task");
    }
}


