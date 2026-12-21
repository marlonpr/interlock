#include "siga_alto_interlock.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "interlock_logic.hpp"
#include "led_panel.h"
#include "sdkconfig.h"
#include "signal_screens.h"
#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
#include "button_toggle.hpp"
#endif

#if defined(CONFIG_SIGA_ALTO_INPUT_BUTTON) && defined(CONFIG_SIGA_ALTO_ENABLE_DEMOS)
#error "Bench demos need the interlock input: disable SIGA_ALTO_ENABLE_DEMOS in the push-button build"
#endif

// Without a task watchdog that reboots, a hung task could leave SIGA on the panel.
#if !CONFIG_ESP_TASK_WDT_EN || !CONFIG_ESP_TASK_WDT_INIT || !CONFIG_ESP_TASK_WDT_PANIC
#error "Interlock mode needs the task watchdog with reboot: enable ESP_TASK_WDT_EN, _INIT and _PANIC"
#endif
#if CONFIG_ESP_TASK_WDT_TIMEOUT_S > 2
#error "The documented frozen-frame limit assumes ESP_TASK_WDT_TIMEOUT_S of 2 s or less"
#endif
#if !(CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT || CONFIG_ESP_SYSTEM_PANIC_SILENT_REBOOT)
#error "A watchdog panic must reboot the board: choose print-and-reboot or silent reboot"
#endif
#if CONFIG_ESP_SYSTEM_PANIC_REBOOT_DELAY_SECONDS > 0
#error "Set ESP_SYSTEM_PANIC_REBOOT_DELAY_SECONDS to 0 so a hang reboots straight away"
#endif
#if CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0
#error "refresh_task never yields on CPU0: disable ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0"
#endif

namespace {

using siga_alto::FaultLatch;
using siga_alto::InterlockLogic;
using siga_alto::InterlockTiming;
using siga_alto::Signal;
using signal_screens::Screen;

constexpr const char* TAG = "INTERLOCK";

// Both inputs come from the opto board's push-pull outputs through 1 kΩ, with a
// 47 kΩ pull-up to 3.3 V at the ESP32. LOW means the contact is closed.
constexpr gpio_num_t SIGA_GPIO = PIN_SIGA_IN; // IN1 / OUT1: SIGA contact
constexpr gpio_num_t ALTO_GPIO = PIN_ALTO_IN; // IN2 / OUT2: ALTO contact

constexpr TickType_t POLL_TICKS = std::max<TickType_t>(1, pdMS_TO_TICKS(10));
constexpr InterlockTiming TIMING{};
constexpr uint32_t FAULT_TOGGLE_MS = 1000; // fault text and ALTO alternate every second

#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
// Push-button build: one normally open push button on IN1 (GPIO34), where the
// SIGA contact goes. IN2 (GPIO36) is neither configured nor read.
using siga_alto::ButtonTiming;
using siga_alto::ButtonToggle;
constexpr ButtonTiming BUTTON_TIMING{};
#endif

constexpr int CENTER_Y = (FACE_HEIGHT - signal_screens::WORD_GLYPH_HEIGHT) / 2;
constexpr int MOTION_AMPLITUDE_PX = 6;      // moving text: maximum offset from the centre
constexpr uint32_t MOTION_PERIOD_MS = 4000; // moving text: one full up-and-down cycle
constexpr float TWO_PI = 6.28318530718f;
static_assert(MOTION_AMPLITUDE_PX <= CENTER_Y, "the moving word would leave the panel");

#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
constexpr gpio_num_t BOOT_GPIO = PIN_MENU;       // active-low mode button
constexpr uint32_t MODE_HOLD_MS = 3000;          // BOOT hold, then release
constexpr uint32_t TIMED_INTERVAL_MS = 3000;     // SIGA/ALTO period in timed demos

// Bench display modes in BOOT order. Every boot starts in INTERLOCK_MOVING.
enum class Mode : uint8_t {
    TIMED,            // SIGA and ALTO alternate every 3 s; the contacts are not shown
    INTERLOCK,        // the contacts decide
    INTERLOCK_MOVING, // the contacts decide; the word moves up and down
    TIMED_MOVING,     // SIGA and ALTO alternate every 3 s, moving; the contacts are not shown
};
constexpr int MODE_COUNT = 4;
constexpr Mode STARTUP_MODE = Mode::INTERLOCK_MOVING;

bool is_timed(Mode mode)
{
    return mode == Mode::TIMED || mode == Mode::TIMED_MOVING;
}

bool is_moving(Mode mode)
{
    return mode == Mode::INTERLOCK_MOVING || mode == Mode::TIMED_MOVING;
}

Mode next_mode(Mode mode)
{
    return static_cast<Mode>((static_cast<int>(mode) + 1) % MODE_COUNT);
}

const char* mode_name(Mode mode)
{
    switch (mode) {
    case Mode::TIMED: return "timed";
    case Mode::INTERLOCK: return "interlock";
    case Mode::INTERLOCK_MOVING: return "interlock, moving text";
    case Mode::TIMED_MOVING: return "timed, moving text";
    }
    return "?";
}
#endif

// Both faces share the same motion phase.
struct View {
    Screen front;
    Screen rear;
    int y;
};

bool operator!=(const View& a, const View& b)
{
    return a.front != b.front || a.rear != b.rear || a.y != b.y;
}

// Store the latch in retained RTC memory. A power-on reset (including EN)
// clears it. Recovery observations are always collected afresh after reset.
constexpr uint32_t FALLA_MAGIC = 0x46414C4Cu; // "FALL"
constexpr uint32_t CONTACT_FALLA_MAGIC = 0x46364354u; // "F6CT"
RTC_NOINIT_ATTR volatile uint32_t s_falla_latch[2];

void store_falla(FaultLatch fault)
{
    uint32_t marker = 0;
    if (fault == FaultLatch::CONTACTS) {
        marker = CONTACT_FALLA_MAGIC;
    } else if (fault == FaultLatch::MANUAL_RESET) {
        marker = FALLA_MAGIC;
    }
    s_falla_latch[0] = marker;
    s_falla_latch[1] = marker == 0 ? 0 : ~marker;
}

FaultLatch restore_falla(esp_reset_reason_t reason)
{
    if (reason == ESP_RST_POWERON) {
        store_falla(FaultLatch::NONE);
        return FaultLatch::NONE;
    }
    const uint32_t marker = s_falla_latch[0];
    const uint32_t check = s_falla_latch[1];
    if (marker == CONTACT_FALLA_MAGIC && check == ~CONTACT_FALLA_MAGIC) {
        return FaultLatch::CONTACTS;
    }
    // A legacy latch has no cause recorded. Require EN for it and for a
    // recognizable record interrupted mid-write.
    if (marker == FALLA_MAGIC || check == ~FALLA_MAGIC ||
        marker == CONTACT_FALLA_MAGIC || check == ~CONTACT_FALLA_MAGIC) {
        return FaultLatch::MANUAL_RESET;
    }
    return FaultLatch::NONE;
}

const char* reset_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON: return "power-on or EN";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "other watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    default: return "other";
    }
}

uint32_t now_ms()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

bool configure_inputs()
{
    gpio_config_t config{};
#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
    config.pin_bit_mask = 1ULL << SIGA_GPIO;
#else
    config.pin_bit_mask = (1ULL << SIGA_GPIO) | (1ULL << ALTO_GPIO);
#endif
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_DISABLE;     // GPIO34-39 have no internal pulls
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    const esp_err_t result = gpio_config(&config);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%d/GPIO%d setup failed: %s", static_cast<int>(SIGA_GPIO),
                 static_cast<int>(ALTO_GPIO), esp_err_to_name(result));
        return false;
    }
#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
    ESP_LOGI(TAG, "GPIO%d = push button (active-low, external pull-up). GPIO%d is not used",
             static_cast<int>(SIGA_GPIO), static_cast<int>(ALTO_GPIO));
#else
    ESP_LOGI(TAG, "GPIO%d = SIGA contact, GPIO%d = ALTO contact (active-low, external pull-ups)",
             static_cast<int>(SIGA_GPIO), static_cast<int>(ALTO_GPIO));
#endif
    return true;
}

#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
bool configure_boot_button()
{
    gpio_config_t config{};
    config.pin_bit_mask = 1ULL << BOOT_GPIO;
    config.mode = GPIO_MODE_INPUT;
    // GPIO0 has a pull-up on the DevKit; the internal one adds margin. GPIO34-39 have none.
    config.pull_up_en =
        GPIO_IS_VALID_OUTPUT_GPIO(BOOT_GPIO) ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    const esp_err_t result = gpio_config(&config);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%d (BOOT) setup failed: %s. The display mode cannot be changed",
                 static_cast<int>(BOOT_GPIO), esp_err_to_name(result));
        return false;
    }
    ESP_LOGI(TAG, "Hold BOOT (GPIO%d) for 3 s, then release, for the next display mode",
             static_cast<int>(BOOT_GPIO));
    return true;
}

// Detects BOOT held for MODE_HOLD_MS and then released; shorter presses do
// nothing. Acting on the release means a stuck or shorted button never changes
// the mode. A press already down at start-up (BOOT held through a watchdog
// reboot, say) is ignored until BOOT has been seen released.
class BootHoldRelease {
public:
    bool update(bool pressed, uint32_t now)
    {
        if (!pressed) {
            const bool long_hold = held_ && now - pressed_at_ >= MODE_HOLD_MS;
            armed_ = true;
            held_ = false;
            return long_hold;
        }
        if (armed_ && !held_) {
            held_ = true;
            pressed_at_ = now;
        }
        return false;
    }

private:
    bool armed_ = false; // BOOT has been seen released since start-up
    bool held_ = false;  // pressed since pressed_at_, with no released sample in between
    uint32_t pressed_at_ = 0;
};
#endif

// Top row of the moving word: up first, MOTION_AMPLITUDE_PX either side of the
// centre, one cycle every MOTION_PERIOD_MS.
int moving_y(uint32_t elapsed_ms)
{
    const float angle =
        TWO_PI * static_cast<float>(elapsed_ms % MOTION_PERIOD_MS) / static_cast<float>(MOTION_PERIOD_MS);
    return CENTER_Y - static_cast<int>(std::lround(MOTION_AMPLITUDE_PX * std::sin(angle)));
}

View view_for(Signal signal, uint32_t fault_age_ms, int word_y)
{
    const bool text_phase = (fault_age_ms / FAULT_TOGGLE_MS) % 2 == 0;
    switch (signal) {
    case Signal::SIGA:
        return {Screen::SIGA, Screen::ALTO, word_y};
    case Signal::ALTO:
        return {Screen::ALTO, Screen::SIGA, word_y};
    case Signal::SIN_SENAL:
        if (text_phase) return {Screen::SIN_SENAL, Screen::SIN_SENAL, CENTER_Y};
        break;
    case Signal::FALLA:
        if (text_phase) return {Screen::FALLA, Screen::FALLA, CENTER_Y};
        break;
    case Signal::STOP:
        break;
    }
    return {Screen::ALTO, Screen::ALTO, word_y};
}

#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
// The input decision only reports FALLA here; the faces are logged by log_faces().
// With the button and its complement as inputs, only a setup fault or a FALLA
// kept through a reboot can reach it.
void log_input_fault(Signal signal, FaultLatch fault)
{
    if (signal != Signal::FALLA) {
        return;
    }
    if (fault == FaultLatch::CONTACTS) {
        ESP_LOGE(TAG, "FALLA latched: contact discrepancy kept from before the reset. To recover, "
                      "hold the button pressed, then released, %u ms each",
                 static_cast<unsigned>(TIMING.recovery_confirm_ms));
    } else {
        ESP_LOGE(TAG, "FALLA latched: setup or retained fault. Repair, then press EN or power-cycle");
    }
}

void log_faces(Signal shown, bool stuck)
{
    switch (shown) {
    case Signal::SIGA:
        ESP_LOGI(TAG, "Front SIGA, rear ALTO");
        break;
    case Signal::ALTO:
        ESP_LOGI(TAG, "Front ALTO, rear SIGA");
        break;
    case Signal::STOP:
        ESP_LOGI(TAG, "Both ALTO. Press the button for front SIGA");
        break;
    case Signal::FALLA:
        if (stuck) {
            ESP_LOGE(TAG, "FALLA: button held for %u ms (stuck button or shorted wires?). "
                          "Release it; both faces then show ALTO",
                     static_cast<unsigned>(BUTTON_TIMING.stuck_ms));
        }
        break;
    case Signal::SIN_SENAL:
        break;
    }
}
#else
void log_change(Signal signal, bool siga_closed, bool alto_closed, FaultLatch fault)
{
    switch (signal) {
    case Signal::SIGA:
        ESP_LOGI(TAG, "Front SIGA, rear ALTO");
        break;
    case Signal::ALTO:
        ESP_LOGI(TAG, "Front ALTO, rear SIGA");
        break;
    case Signal::STOP:
        ESP_LOGI(TAG, "Both ALTO (SIGA contact %s, ALTO contact %s)",
                 siga_closed ? "closed" : "open", alto_closed ? "closed" : "open");
        break;
    case Signal::SIN_SENAL:
        ESP_LOGW(TAG, "SIN SEÑAL: both contacts open for %u ms. Check the field cable, "
                      "the 12 V loop supply and the interlock's power",
                 static_cast<unsigned>(TIMING.discrepancy_ms));
        break;
    case Signal::FALLA:
        if (fault == FaultLatch::CONTACTS) {
            ESP_LOGE(TAG, "FALLA latched: contact discrepancy (%u ms). To recover, hold "
                          "each exclusive contact state for %u ms",
                     static_cast<unsigned>(TIMING.discrepancy_ms),
                     static_cast<unsigned>(TIMING.recovery_confirm_ms));
        } else {
            ESP_LOGE(TAG, "FALLA latched: setup or retained fault. Repair, then press EN or power-cycle");
        }
        break;
    }
}
#endif

#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
void log_mode(Mode mode)
{
    if (is_timed(mode)) {
        ESP_LOGW(TAG, "Mode: %s. Bench demo. SIGA/ALTO alternate without the contacts", mode_name(mode));
    } else {
        ESP_LOGI(TAG, "Mode: %s", mode_name(mode));
    }
}
#endif

} // namespace

void run_siga_alto_interlock(void)
{
    const esp_reset_reason_t reset_reason = esp_reset_reason();
    FaultLatch stored_fault = restore_falla(reset_reason);
    InterlockLogic logic(TIMING, stored_fault);

#if defined(CONFIG_SIGA_ALTO_INPUT_BUTTON)
    ESP_LOGI(TAG, "SIGA/ALTO firmware V7 (two faces, push-button build) - 100%% brightness");
#elif defined(CONFIG_SIGA_ALTO_ENABLE_DEMOS)
    ESP_LOGW(TAG, "SIGA/ALTO interlock firmware V7 (two faces, bench demos enabled) - 100%% brightness");
#else
    ESP_LOGI(TAG, "SIGA/ALTO interlock firmware V7 (two faces, normal build) - 100%% brightness");
#endif
    ESP_LOGI(TAG, "Reset reason: %s", reset_name(reset_reason));
    if (logic.fault_latched()) {
        ESP_LOGE(TAG, "FALLA kept from before the reset");
    }

    // Watch this task: if it stalls (or blocks in swap_buffers() because the
    // refresh stalled), the board reboots within the timeout instead of
    // holding the last frame. Without the watchdog, SIGA is never shown.
    const esp_err_t wdt_result = esp_task_wdt_add(nullptr);
    const bool wdt_active = wdt_result == ESP_OK;
    if (!wdt_active) {
        ESP_LOGE(TAG, "Task watchdog not active (%s): showing FALLA", esp_err_to_name(wdt_result));
        logic.force_fault();
    }

    View shown{Screen::ALTO, Screen::ALTO, CENTER_Y};
    signal_screens::show_frame(shown.front, shown.rear, shown.y);

    // refresh_task registers before it presents its first frame, so its result
    // is known now. Without it, a stalled refresh could go unnoticed.
    if (!led_panel_refresh_watched()) {
        ESP_LOGE(TAG, "refresh_task is not watched by the task watchdog: showing FALLA");
        logic.force_fault();
    }

    const bool inputs_ready = configure_inputs();
    if (!inputs_ready) {
        logic.force_fault();
    }

    const uint32_t start = now_ms();
    Signal last_signal = Signal::STOP;
    uint32_t fault_since_ms = start;
    uint32_t motion_since_ms = start;

#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
    const bool boot_ready = configure_boot_button();
    BootHoldRelease boot_button;
    Mode mode = STARTUP_MODE;
    bool timed_siga = false;
    uint32_t timed_since_ms = start;
    log_mode(mode);
#elif defined(CONFIG_SIGA_ALTO_INPUT_BUTTON)
    ButtonToggle button(BUTTON_TIMING);
    Signal last_shown = Signal::STOP;
    ESP_LOGI(TAG, "Mode: push button on IN1, moving text. Press for front SIGA; each press swaps the faces");
#else
    ESP_LOGI(TAG, "Mode: interlock, moving text");
#endif

    for (;;) {
        const uint32_t now = now_ms();

        // One front decision drives both faces. The contacts are checked in
        // every mode, including the timed bench demos.
#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
        // Push-button build: the input decision gets the button and its
        // complement, so after 30 ms it reports a steady press (SIGA) or a
        // steady release (ALTO), and never SIN SEÑAL or a contact FALLA.
        const bool pressed = inputs_ready && gpio_get_level(SIGA_GPIO) == 0;
        const bool siga_closed = pressed;
        const bool alto_closed = inputs_ready && !pressed;
#else
        const bool siga_closed = inputs_ready && gpio_get_level(SIGA_GPIO) == 0;
        const bool alto_closed = inputs_ready && gpio_get_level(ALTO_GPIO) == 0;
#endif
        const Signal signal = logic.update(siga_closed, alto_closed, now);
        const FaultLatch fault = logic.fault_latch();
        const bool recovered = stored_fault == FaultLatch::CONTACTS && fault == FaultLatch::NONE;
        if (fault != stored_fault) {
            store_falla(fault);
            stored_fault = fault;
        }
        if (recovered) {
            ESP_LOGI(TAG, "FALLA cleared after full input cycle");
        }

        if (signal != last_signal) {
#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
            log_input_fault(signal, fault);
#else
            log_change(signal, siga_closed, alto_closed, fault);
#endif
            if (signal == Signal::SIN_SENAL || signal == Signal::FALLA) {
                fault_since_ms = now;
            }
            last_signal = signal;
        }

        Signal display_signal = signal;
        bool moving = true;
#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
        Mode new_mode = mode;
        const bool mode_requested =
            boot_button.update(boot_ready && gpio_get_level(BOOT_GPIO) == 0, now);
        if (recovered) {
            // Resume the live contact display even if a timed demo was selected.
            new_mode = is_timed(mode) ? STARTUP_MODE : mode;
        } else if (mode_requested) {
            new_mode = next_mode(mode);
        }
        if (new_mode != mode) {
            if (is_moving(new_mode) && !is_moving(mode)) {
                motion_since_ms = now;
            }
            if (is_timed(new_mode)) {
                timed_siga = false;
                timed_since_ms = now;
            }
            mode = new_mode;
            log_mode(mode);
        }

        if (is_timed(mode) && now - timed_since_ms >= TIMED_INTERVAL_MS) {
            timed_siga = !timed_siga;
            timed_since_ms = now;
        }
        if (is_timed(mode) && (signal == Signal::SIGA || signal == Signal::ALTO)) {
            display_signal = timed_siga ? Signal::SIGA : Signal::ALTO;
        }
        moving = is_moving(mode);
#endif
#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
        // The input decision now means "pressed" or "released"; the toggle
        // chooses the faces.
        display_signal = button.update(signal, now);
        if (display_signal != last_shown) {
            if (display_signal == Signal::FALLA && signal != Signal::FALLA) {
                fault_since_ms = now; // a held press: its FALLA text starts now
            }
            log_faces(display_signal, button.stuck());
            last_shown = display_signal;
        }
#endif

        const int word_y = moving ? moving_y(now - motion_since_ms) : CENTER_Y;
        const View view = view_for(display_signal, now - fault_since_ms, word_y);
        if (view != shown) {
            signal_screens::show_frame(view.front, view.rear, view.y);
            shown = view;
        }

        if (wdt_active) {
            esp_task_wdt_reset();
        }
        vTaskDelay(POLL_TICKS);
    }
}
