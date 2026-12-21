// Host simulation of run_siga_alto_interlock(), with scripted contacts and BOOT
// presses. Build three ways: plain, with CONFIG_SIGA_ALTO_ENABLE_DEMOS, and with
// CONFIG_SIGA_ALTO_INPUT_BUTTON (the push-button build: one simple push button on
// the SIGA input, IN1, and nothing read on IN2). The fake RTC
// keeps the FALLA record until a simulated power-on reset.
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_panel.h"
#include "sdkconfig.h"
#include "siga_alto_interlock.h"

namespace {

struct Restart {};
struct EndOfSim {};

using Intervals = std::vector<std::pair<uint32_t, uint32_t>>; // [start, end) in ms

bool in(const Intervals& intervals, uint32_t t)
{
    for (const auto& [a, b] : intervals) {
        if (t >= a && t < b) return true;
    }
    return false;
}

struct Inputs {
    Intervals siga; // SIGA contact closed
    Intervals alto; // ALTO contact closed
    Intervals boot; // BOOT pressed
};

constexpr uint32_t FOREVER = 0xFFFFFFF0u;
constexpr uint32_t BOOT_TIME_MS = 300; // esp_restart() to the first loop pass
constexpr uint32_t NONE = 0xFFFFFFFFu;
constexpr int TAG_FIRST_ROW = 56;

uint32_t g_now = 0;
uint32_t g_end = 0;
Inputs g_in;
esp_reset_reason_t g_reason = ESP_RST_POWERON;
bool g_wdt_registration_ok = true;
bool g_wdt_subscribed = false;
uint32_t g_wdt_fed = 0;
uint32_t g_wdt_max_gap = 0;
bool g_boot_pullup = false;
bool g_boot_configured = false;
bool g_boot_sampled = false;
bool g_alto_sampled = false;
uint64_t g_input_mask = 0;

uint8_t g_fb[VIRT_HEIGHT][VIRT_WIDTH][3];

struct Face {
    char bg;    // 'R' ALTO, 'G' SIGA, 'K' fault text, '?' other
    bool tag;   // anything drawn in rows 56-63, below the lowest word (word screens)
    int top;    // first row with text
    int bottom; // last row with text, above the tag rows on word screens
};

struct Frame {
    uint32_t t;
    Face front;
    Face rear;
    bool same_pixels;
};

std::vector<Frame> g_frames;
std::map<std::string, std::vector<uint8_t>> g_unique; // face backgrounds and top row -> pixels

struct Log {
    uint32_t t;
    std::string text;
};
std::vector<Log> g_logs;

struct BootRecord {
    uint32_t t;
    esp_reset_reason_t reason;
};
std::vector<BootRecord> g_boots;

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond, ...)                                              \
    do {                                                              \
        ++g_checks;                                                   \
        if (!(cond)) {                                                \
            ++g_failures;                                             \
            std::printf("   FAIL line %d: ", __LINE__);               \
            std::printf(__VA_ARGS__);                                 \
            std::printf("\n");                                        \
        }                                                             \
    } while (0)

} // namespace

extern "C" {

esp_err_t gpio_config(const gpio_config_t* config)
{
    if (config->pin_bit_mask & ((1ULL << PIN_SIGA_IN) | (1ULL << PIN_ALTO_IN))) {
        g_input_mask = config->pin_bit_mask;
    }
    if (config->pin_bit_mask & (1ULL << PIN_MENU)) {
        g_boot_configured = true;
        g_boot_pullup = config->pull_up_en == GPIO_PULLUP_ENABLE;
    }
    return ESP_OK;
}

int gpio_get_level(gpio_num_t pin)
{
    if (pin == PIN_SIGA_IN) return in(g_in.siga, g_now) ? 0 : 1;
    if (pin == PIN_ALTO_IN) {
        g_alto_sampled = true;
        return in(g_in.alto, g_now) ? 0 : 1;
    }
    if (pin == PIN_MENU) {
        g_boot_sampled = true;
        return in(g_in.boot, g_now) ? 0 : 1;
    }
    return 1;
}

const char* esp_err_to_name(esp_err_t code)
{
    return code == ESP_OK ? "ESP_OK" : "ESP_ERR";
}

void sim_log(char level, const char* tag, const char* format, ...)
{
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    g_logs.push_back({g_now, std::string(1, level) + " " + tag + ": " + text});
}

esp_reset_reason_t esp_reset_reason(void)
{
    return g_reason;
}

void esp_restart(void)
{
    throw Restart{};
}

esp_err_t esp_task_wdt_add(TaskHandle_t)
{
    if (!g_wdt_registration_ok) return ESP_FAIL;
    g_wdt_subscribed = true;
    g_wdt_fed = g_now;
    return ESP_OK;
}

esp_err_t esp_task_wdt_reset(void)
{
    if (!g_wdt_subscribed) return ESP_ERR_NOT_FOUND;
    g_wdt_fed = g_now;
    return ESP_OK;
}

esp_err_t esp_task_wdt_status(TaskHandle_t)
{
    return g_wdt_subscribed ? ESP_OK : ESP_ERR_NOT_FOUND;
}

int64_t esp_timer_get_time(void)
{
    return static_cast<int64_t>(g_now) * 1000;
}

TickType_t xTaskGetTickCount(void)
{
    return g_now / (1000 / configTICK_RATE_HZ);
}

void vTaskDelay(TickType_t ticks)
{
    g_now += ticks * (1000 / configTICK_RATE_HZ);
    if (g_wdt_subscribed) g_wdt_max_gap = std::max(g_wdt_max_gap, g_now - g_wdt_fed);
    if (g_now >= g_end) throw EndOfSim{};
}

void fill_rect(int x, int y, int w, int h, int r, int g, int b)
{
    for (int yy = y; yy < y + h; ++yy) {
        for (int xx = x; xx < x + w; ++xx) {
            if (xx >= 0 && xx < VIRT_WIDTH && yy >= 0 && yy < VIRT_HEIGHT) {
                g_fb[yy][xx][0] = static_cast<uint8_t>(r);
                g_fb[yy][xx][1] = static_cast<uint8_t>(g);
                g_fb[yy][xx][2] = static_cast<uint8_t>(b);
            }
        }
    }
}

static Face inspect_face(int face_y)
{
    const uint8_t* corner = g_fb[face_y][0];
    Face face{'?', false, -1, -1};
    if (corner[0] == 255 && corner[1] == 0 && corner[2] == 0) face.bg = 'R';
    if (corner[0] == 0 && corner[1] == 255 && corner[2] == 0) face.bg = 'G';
    if (corner[0] == 0 && corner[1] == 0 && corner[2] == 0) face.bg = 'K';
    const bool word_screen = face.bg == 'R' || face.bg == 'G';
    for (int y = 0; y < FACE_HEIGHT; ++y) {
        bool text = false;
        for (int x = 0; x < VIRT_WIDTH; ++x) {
            text = text || std::memcmp(g_fb[face_y + y][x], corner, 3) != 0;
        }
        if (!text) continue;
        if (word_screen && y >= TAG_FIRST_ROW) {
            face.tag = true;
            continue;
        }
        if (face.top < 0) face.top = y;
        face.bottom = y;
    }
    return face;
}

void swap_buffers(void)
{
    const auto* pixels = reinterpret_cast<const uint8_t*>(&g_fb);
    const Frame f{
        g_now, inspect_face(0), inspect_face(FACE_HEIGHT),
        std::memcmp(pixels, pixels + sizeof g_fb / 2, sizeof g_fb / 2) == 0,
    };
    g_frames.push_back(f);
    const std::string key = std::string(1, f.front.bg) + f.rear.bg + "_" +
                            std::to_string(f.front.top);
    if (!g_unique.count(key)) {
        g_unique[key] = std::vector<uint8_t>(pixels, pixels + sizeof g_fb);
    }
}

bool led_panel_refresh_watched(void)
{
    return true;
}

} // extern "C"


namespace {

// Runs the board from a reset with the given reason until end_ms. An
// esp_restart() reboots it with reset reason SW.
void run_board(esp_reset_reason_t first_reason, uint32_t end_ms)
{
    g_end = end_ms;
    esp_reset_reason_t reason = first_reason;
    for (;;) {
        g_reason = reason;
        g_wdt_subscribed = false; // a reset drops every watchdog subscription
        g_boots.push_back({g_now, reason});
        try {
            run_siga_alto_interlock();
            CHECK(false, "run_siga_alto_interlock() returned at %u ms", g_now);
            return;
        } catch (const Restart&) {
            g_now += BOOT_TIME_MS;
            reason = ESP_RST_SW;
        } catch (const EndOfSim&) {
            return;
        }
    }
}

void start(const char* title, Inputs inputs)
{
    std::printf("%s\n", title);
    g_now = 0;
    g_end = 0;
    g_in = std::move(inputs);
    g_wdt_registration_ok = true;
    g_wdt_subscribed = false;
    g_wdt_fed = 0;
    g_wdt_max_gap = 0;
    g_boot_pullup = false;
    g_boot_configured = false;
    g_boot_sampled = false;
    g_alto_sampled = false;
    g_input_mask = 0;
    g_frames.clear();
    g_logs.clear();
    g_boots.clear();
}

uint32_t log_time(const char* text, uint32_t from = 0)
{
    for (const Log& log : g_logs) {
        if (log.t >= from && log.text.find(text) != std::string::npos) return log.t;
    }
    return NONE;
}

// Time of each mode change, with the mode's name as logged.
std::vector<std::pair<uint32_t, std::string>> mode_changes()
{
    std::vector<std::pair<uint32_t, std::string>> out;
    const std::string key = "Mode: ";
    for (const Log& log : g_logs) {
        const std::size_t at = log.text.find(key);
        if (at == std::string::npos) continue;
        std::string name = log.text.substr(at + key.size());
        name = name.substr(0, name.find('.'));
        out.emplace_back(log.t, name);
    }
    return out;
}

std::vector<Frame> frames_between(uint32_t from, uint32_t to)
{
    std::vector<Frame> out;
    for (const Frame& f : g_frames) {
        if (f.t >= from && f.t < to) out.push_back(f);
    }
    return out;
}

// The last frame drawn at time t (the one left on the panel), or nullptr.
const Frame* frame_at(uint32_t t)
{
    const Frame* found = nullptr;
    for (const Frame& f : g_frames) {
        if (f.t == t) found = &f;
    }
    return found;
}

// The frame on the panel at time t: the last one drawn at or before t.
const Frame* shown_at(uint32_t t)
{
    const Frame* found = nullptr;
    for (const Frame& f : g_frames) {
        if (f.t <= t) found = &f;
    }
    return found;
}

void check_faces(uint32_t at, char front, char rear)
{
    const Frame* frame = shown_at(at);
    CHECK(frame && frame->front.bg == front && frame->rear.bg == rear,
          "%u ms: expected front %c and rear %c; got %c and %c", at, front, rear,
          frame ? frame->front.bg : '?', frame ? frame->rear.bg : '?');
}

void check_common()
{
    CHECK(g_wdt_max_gap <= 20, "watchdog fed with a gap of %u ms", g_wdt_max_gap);
#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
    CHECK(g_boot_configured && g_boot_pullup && g_boot_sampled, "BOOT input not set up for demos");
#else
    CHECK(!g_boot_configured && !g_boot_sampled, "normal firmware configured or read BOOT");
#endif
#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
    CHECK(!g_alto_sampled, "the push-button build read IN2");
    CHECK(g_input_mask == (1ULL << PIN_SIGA_IN), "the push-button build configured more than IN1");
#endif
    for (const Frame& f : g_frames) {
        CHECK(!f.front.tag && !f.rear.tag, "%u ms: word crossed its face bounds", f.t);
        CHECK(f.front.bg != '?' && f.rear.bg != '?', "%u ms: unknown screen", f.t);
        CHECK(f.front.bg != 'G' || f.rear.bg != 'G', "%u ms: both faces show SIGA", f.t);
        CHECK((f.front.bg != 'K' && f.rear.bg != 'K') || f.same_pixels,
              "%u ms: the faces show different faults", f.t);
        CHECK(f.front.bg != f.rear.bg || f.same_pixels,
              "%u ms: matching backgrounds should show the same pixels", f.t);
        CHECK(f.front.top >= 0 && f.rear.top == f.front.top && f.rear.bottom == f.front.bottom,
              "%u ms: face text does not align", f.t);
    }
}

// Word frames in [from, to): count, lowest and highest top row, and how many show SIGA.
struct WordStats {
    int count = 0;
    int siga = 0;
    int rear_siga = 0;
    int min_top = 99;
    int max_top = -1;
    int fault = 0;
};

WordStats word_stats(uint32_t from, uint32_t to)
{
    WordStats s;
    for (const Frame& f : frames_between(from, to)) {
        if (f.front.bg == 'K') {
            ++s.fault;
            continue;
        }
        ++s.count;
        s.siga += f.front.bg == 'G';
        s.rear_siga += f.rear.bg == 'G';
        s.min_top = std::min(s.min_top, f.front.top);
        s.max_top = std::max(s.max_top, f.front.top);
    }
    return s;
}

const Intervals ALTO_ALWAYS{{0, FOREVER}};

#ifndef CONFIG_SIGA_ALTO_INPUT_BUTTON
void scenario_interlock_and_taps()
{
    start("Power-up in moving interlock, with BOOT held and released",
          {{{2000, 5000}}, {{0, 2000}, {5000, FOREVER}}, {{1000, 1200}, {6000, 8900}}});
#ifndef CONFIG_SIGA_ALTO_ENABLE_DEMOS
    g_in.boot.emplace_back(10000, 13000);
    g_in.boot.emplace_back(16000, 19200);
#endif
    run_board(ESP_RST_POWERON, 23000);
    const auto modes = mode_changes();
    CHECK(modes.size() == 1 && modes[0].first == 0 && modes[0].second == "interlock, moving text",
          "expected only the start-up mode, got %u mode logs", static_cast<unsigned>(modes.size()));
    CHECK(!g_frames.empty() && g_frames.front().front.bg == 'R' && g_frames.front().rear.bg == 'R' &&
              g_frames.front().front.top == 18,
          "the first frame must show centered ALTO on both faces");
    const WordStats moving = word_stats(0, 23000);
    CHECK(moving.min_top == 12 && moving.max_top == 24, "startup motion spans y %d..%d",
          moving.min_top, moving.max_top);
    for (const Frame& frame : g_frames) {
        const char expected = frame.t >= 2030 && frame.t < 5000 ? 'G' : 'R';
        const char rear = (frame.t >= 30 && frame.t < 2000) || frame.t >= 5030 ? 'G' : 'R';
        CHECK(frame.front.bg == expected, "startup display at %u ms showed %c", frame.t, frame.front.bg);
        CHECK(frame.rear.bg == rear, "startup rear display at %u ms showed %c", frame.t, frame.rear.bg);
    }
    const Frame* siga = frame_at(2030);
    CHECK(siga && siga->front.bg == 'G', "SIGA not shown at 2.03 s");
    const Frame* alto = frame_at(5000);
    CHECK(alto && alto->front.bg == 'R', "ALTO not shown at 5 s");
    check_faces(20, 'R', 'R');
    check_faces(30, 'R', 'G');
    check_faces(2020, 'R', 'R');
    check_faces(2030, 'G', 'R');
    check_faces(5020, 'R', 'R');
    check_faces(5030, 'R', 'G');
    check_common();
}

void scenario_loss_of_signal()
{
    start("Both faces show the same loss-of-signal sequence",
          {{{3000, FOREVER}}, {{0, 1000}}, {}});
    run_board(ESP_RST_POWERON, 4000);
    check_faces(990, 'R', 'G');
    check_faces(1000, 'R', 'R');
    check_faces(1490, 'R', 'R');
    check_faces(1500, 'K', 'K');
    const Frame* fault = frame_at(1500);
    CHECK(fault && fault->front.top == 7, "SIN SEÑAL missing at the 500 ms threshold");
    check_faces(2500, 'R', 'R');
    check_faces(3020, 'R', 'R');
    check_faces(3030, 'G', 'R');
    check_common();
}
#endif

#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
void scenario_cycle()
{
    start("Hold and release steps interlock moving -> timed moving -> timed -> interlock ->\n"
          "   interlock moving; both interlock modes follow the contacts",
          {{{6000, 8000}, {18000, 19000}},
           {{0, 6000}, {8000, 9000}, {10500, 18000}, {19000, FOREVER}},
           {{14000, 17000}, {21000, 21300}, {24000, 27000}, {31000, 31500},
            {34000, 37000}, {41000, 44000}}});
    run_board(ESP_RST_POWERON, 48000);
    const auto modes = mode_changes();
    const std::vector<std::pair<uint32_t, std::string>> expected{
        {0, "interlock, moving text"},
        {17000, "timed, moving text"},
        {27000, "timed"},
        {37000, "interlock"},
        {44000, "interlock, moving text"},
    };
    CHECK(modes == expected, "mode changes differ (%u logged)", static_cast<unsigned>(modes.size()));

    // Interlock, moving text: follows the contacts, the word moves, the fault text does not.
    const WordStats moving = word_stats(0, 17000);
    CHECK(moving.min_top == 12 && moving.max_top == 24, "moving interlock: y %d..%d", moving.min_top,
          moving.max_top);
    for (const Frame& f : frames_between(0, 17000)) {
        const bool siga_expected = f.t >= 6030 && f.t < 8000;
        if (f.front.bg != 'K') {
            CHECK((f.front.bg == 'G') == siga_expected, "moving interlock at %u ms showed %c", f.t, f.front.bg);
        }
    }
    const Frame* siga = frame_at(6030);
    CHECK(siga && siga->front.bg == 'G', "moving interlock did not show SIGA 30 ms after the contact");
    const Frame* sin_senal = frame_at(9500);
    CHECK(sin_senal && sin_senal->front.bg == 'K' && sin_senal->front.top == 7, "SIN SEÑAL not shown at 9.5 s");
    CHECK(moving.fault == 1, "fault text drawn %d times (it must not move)", moving.fault);

    // Timed, moving text: ignores the SIGA contact at 18-19 s, starts on ALTO.
    const WordStats timed_moving = word_stats(17000, 27000);
    CHECK(timed_moving.fault == 0, "fault text in a timed mode");
    CHECK(timed_moving.min_top == 12 && timed_moving.max_top == 24, "timed moving: y %d..%d",
          timed_moving.min_top, timed_moving.max_top);
    CHECK(word_stats(17000, 20000).siga == 0, "timed mode showed SIGA before 20 s");
    const Frame* t20 = frame_at(20000);
    const Frame* t23 = frame_at(23000);
    const Frame* t26 = frame_at(26000);
    CHECK(t20 && t20->front.bg == 'G' && t23 && t23->front.bg == 'R' && t26 && t26->front.bg == 'G',
          "timed moving mode did not alternate every 3 s");

    // Timed: centred, starts on ALTO, alternates every 3 s; the tap at 31 s changes nothing.
    const std::vector<Frame> timed = frames_between(27000, 37000);
    CHECK(timed.size() == 4, "timed mode drew %u frames, expected 4", static_cast<unsigned>(timed.size()));
    if (timed.size() == 4) {
        CHECK(timed[0].t == 27000 && timed[0].front.bg == 'R' && timed[1].t == 30000 && timed[1].front.bg == 'G' &&
                  timed[2].t == 33000 && timed[2].front.bg == 'R' && timed[3].t == 36000 && timed[3].front.bg == 'G',
              "timed mode sequence differs");
        for (const Frame& f : timed) CHECK(f.front.top == 18, "timed mode word at y=%d", f.front.top);
    }

    // Back in interlock mode: ALTO from the contacts, centred.
    const Frame* back = frame_at(37000);
    CHECK(back && back->front.bg == 'R' && back->front.top == 18, "interlock mode not back at 37 s");
    CHECK(frames_between(37001, 44000).empty(), "frames after returning to centred interlock mode");
    const WordStats cycle_complete = word_stats(44000, 48000);
    CHECK(cycle_complete.min_top == 12 && cycle_complete.max_top == 24 && cycle_complete.siga == 0,
          "ALTO did not resume moving after a full cycle through the modes");
    check_common();
}

void scenario_timed_modes_continue()
{
    start("Each timed bench mode continues past ten minutes",
          {{}, ALTO_ALWAYS, {{1000, 4000}, {630000, 633000}}});
    run_board(ESP_RST_POWERON, 1240000);
    const std::vector<std::pair<uint32_t, std::string>> expected{
        {0, "interlock, moving text"}, {4000, "timed, moving text"}, {633000, "timed"},
    };
    CHECK(mode_changes() == expected, "a timed mode changed without a BOOT release");
    const Frame* moving = shown_at(607000);
    CHECK(moving && moving->front.bg == 'G', "moving demo stopped its timed alternation");
    const Frame* centered = shown_at(1236000);
    CHECK(centered && centered->front.bg == 'G' && centered->front.top == 18,
          "centered demo stopped its timed alternation");
    check_common();
}

void scenario_stuck()
{
    start("BOOT stuck from start-up or from 5 s leaves the mode selected",
          {{}, ALTO_ALWAYS, {{0, FOREVER}}});
    run_board(ESP_RST_POWERON, 20000);
    CHECK(mode_changes().size() == 1, "stuck BOOT from start-up changed the mode");
    const WordStats from_startup = word_stats(16000, 20000);
    CHECK(from_startup.min_top == 12 && from_startup.max_top == 24 && from_startup.siga == 0,
          "moving ALTO did not continue with BOOT stuck from start-up");
    check_common();

    start("   (from 5 s)", {{}, ALTO_ALWAYS, {{5000, FOREVER}}});
    run_board(ESP_RST_POWERON, 20000);
    CHECK(mode_changes().size() == 1, "stuck BOOT from 5 s changed the mode");
    const WordStats from_press = word_stats(16000, 20000);
    CHECK(from_press.min_top == 12 && from_press.max_top == 24 && from_press.siga == 0,
          "moving ALTO did not continue with BOOT stuck from 5 s");
    check_common();
}
#endif

#ifndef CONFIG_SIGA_ALTO_INPUT_BUTTON
void scenario_falla_across_reset()
{
    start("FALLA overrides display modes and requires a fresh cycle after reboot",
          {{{10000, 11000}, {20000, 21500}}, {{0, 20000}, {21500, FOREVER}},
           {{5000, 8000}, {12000, 15000}, {16000, 19000}}});
    run_board(ESP_RST_POWERON, 20000);
    CHECK(log_time("FALLA latched") == 10500, "FALLA latched at %u", log_time("FALLA latched"));
    const Frame* falla = frame_at(10500);
    CHECK(falla && falla->front.bg == 'K' && falla->front.top == 18, "FALLA did not override the display");
    const WordStats latched = word_stats(10500, 20000);
    CHECK(latched.siga == 0 && latched.rear_siga == 0, "SIGA shown while latched");
    check_faces(10500, 'K', 'K');
    check_faces(11500, 'R', 'R');
    const auto modes = mode_changes();
#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
    CHECK(modes.size() == 4 && modes[3].first == 19000 && modes[3].second == "interlock",
          "not back in interlock mode at 19 s");
#else
    CHECK(modes.size() == 1, "BOOT changed the mode while latched in the normal build");
#endif
    CHECK(log_time("FALLA cleared") == NONE, "ALTO-only cleared the fault");
    check_common();

    // ALTO had qualified before the reset. SIGA-only after the reset must
    // leave FALLA latched until ALTO also qualifies in this boot.
    g_wdt_max_gap = 0;
    run_board(ESP_RST_TASK_WDT, 23000);
    const auto after_reboot = mode_changes();
    CHECK(after_reboot.size() == modes.size() + 1 && after_reboot.back().first == 20000 &&
              after_reboot.back().second == "interlock, moving text",
          "watchdog reboot did not select moving interlock mode");
    CHECK(log_time("FALLA kept from before the reset", 20000) == 20000, "FALLA lost across the reboot");
    const Frame* kept = frame_at(20000);
    CHECK(kept && kept->front.bg == 'K', "FALLA text not shown after the reboot");
    const WordStats before_recovery = word_stats(20000, 22500);
    CHECK(before_recovery.siga == 0 && before_recovery.rear_siga == 0,
          "SIGA shown before the new cycle completed");
    CHECK(log_time("FALLA cleared") == 22500, "recovery did not require a fresh ALTO dwell");
    check_faces(22500, 'R', 'G');
    CHECK(log_time("FALLA cleared", 22510) == NONE, "recovery logged twice");

    run_board(ESP_RST_TASK_WDT, 24000);
    CHECK(log_time("FALLA kept from before the reset", 23000) == NONE,
          "recovered fault returned after the next reboot");
    check_common();
}

void scenario_recovery_at_changeover()
{
    for (const bool overlap : {false, true}) {
        const uint32_t alto_opens = overlap ? 2020 : 1980;
        start(overlap ? "FALLA clears with a 20 ms overlap" : "FALLA clears with a 20 ms gap",
              {{{0, 600}, {2000, FOREVER}}, {{0, alto_opens}}, {}});
        run_board(ESP_RST_POWERON, 5000);
        const uint32_t clear_at = std::max(2000u, alto_opens) + 1000;
        CHECK(log_time("FALLA latched") == 500, "FALLA missing at 500 ms");
        CHECK(log_time("FALLA cleared") == clear_at, "FALLA cleared at %u, expected %u",
              log_time("FALLA cleared"), clear_at);
        const WordStats before = word_stats(0, clear_at);
        CHECK(before.siga == 0 && before.rear_siga == 0, "SIGA appeared before recovery");
        check_faces(clear_at, 'G', 'R');
        check_common();
    }
}
#endif

#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
void scenario_held_through_reset()
{
    start("BOOT held through a watchdog reboot is ignored until released",
          {{}, ALTO_ALWAYS, {{0, 6000}, {8000, 11100}}});
    run_board(ESP_RST_POWERON, 10); // clears any FALLA record from earlier scenarios
    g_frames.clear();
    g_logs.clear();
    run_board(ESP_RST_TASK_WDT, 15000);
    const auto modes = mode_changes();
    CHECK(modes.size() == 2 && modes[0].second == "interlock, moving text" &&
              modes[1].first == 11100 && modes[1].second == "timed, moving text",
          "expected one mode change, at 11.1 s");
    check_common();
}

void scenario_bounce()
{
    start("BOOT contact bounce around the press and the release",
          {{}, ALTO_ALWAYS, {{1000, 1010}, {1020, 4030}, {4040, 4050}}});
    run_board(ESP_RST_POWERON, 9000);
    const auto modes = mode_changes();
    CHECK(modes.size() == 2 && modes[1].first == 4030, "expected one mode change, at 4.03 s");
    check_common();
}

void scenario_recovery_returns_to_interlock()
{
    start("Completing recovery in a timed mode resumes the live contacts",
          {{{6000, 7800}}, {{0, 6600}, {7820, FOREVER}}, {{1000, 4000}}});
    run_board(ESP_RST_POWERON, 12000);
    CHECK(log_time("FALLA latched") == 6500, "FALLA latched at %u", log_time("FALLA latched"));
    CHECK(log_time("FALLA cleared") == 8820, "FALLA cleared at %u", log_time("FALLA cleared"));
    const WordStats latched = word_stats(6500, 8820);
    CHECK(latched.siga == 0 && latched.rear_siga == 0, "SIGA shown during FALLA");
    const auto modes = mode_changes();
    CHECK(modes.size() == 3 && modes[1].second == "timed, moving text" &&
              modes[2].first == 8820 && modes[2].second == "interlock, moving text",
          "recovery did not return to moving interlock mode");
    check_faces(8820, 'R', 'G');
    check_common();
}

void scenario_signal_loss_overrides_demo()
{
    start("Loss of signal overrides the timed demo on both faces",
          {{}, {{0, 7500}, {9200, FOREVER}}, {{1000, 4000}}});
    run_board(ESP_RST_POWERON, 10500);
    check_faces(7000, 'G', 'R');
    check_faces(7500, 'R', 'R');
    check_faces(8000, 'K', 'K');
    check_faces(9000, 'R', 'R');
    check_faces(9220, 'R', 'R');
    check_faces(9230, 'G', 'R');
    check_common();
}
#endif

void scenario_watchdog_setup_fault()
{
    start("A watchdog setup fault remains latched through valid contact cycles",
          {{{500, 2500}, {8500, 10500}}, {{0, 500}, {2500, 8500}, {10500, FOREVER}},
           {{1000, 4000}}});
    g_wdt_registration_ok = false;
    run_board(ESP_RST_POWERON, 8000);
    CHECK(log_time("FALLA latched: setup") == 0, "watchdog setup fault did not latch");
    const WordStats setup = word_stats(0, 8000);
    CHECK(setup.siga == 0 && setup.rear_siga == 0, "SIGA shown with watchdog unavailable");

    g_wdt_registration_ok = true;
    run_board(ESP_RST_TASK_WDT, 12500);
    CHECK(log_time("FALLA kept from before the reset", 8000) == 8000,
          "setup fault lost after the restart");
    CHECK(log_time("FALLA cleared") == NONE, "contact cycle cleared a setup fault");
    const WordStats retained = word_stats(8000, 12500);
    CHECK(retained.siga == 0 && retained.rear_siga == 0, "SIGA shown with a retained setup fault");
    check_common();
}

#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
// A simple push button on IN1 (the SIGA input). IN2 is not wired.
Inputs button(const Intervals& presses)
{
    return Inputs{presses, {}, {}};
}

int count_logs(const char* text)
{
    int n = 0;
    for (const Log& log : g_logs) {
        n += log.text.find(text) != std::string::npos;
    }
    return n;
}

// The panel shows the given front and rear from `from` until `to`.
void check_span(uint32_t from, uint32_t to, char front, char rear)
{
    check_faces(from, front, rear);
    for (const Frame& f : frames_between(from, to)) {
        CHECK(f.front.bg == front && f.rear.bg == rear,
              "%u ms: expected front %c and rear %c; got %c and %c", f.t, front, rear, f.front.bg,
              f.rear.bg);
    }
}

void scenario_button_presses()
{
    start("Push button: both ALTO until the first press, then each press swaps the faces",
          button({{2000, 2300}, {5000, 5200}, {8000, 8150}}));
    run_board(ESP_RST_POWERON, 11000);
    const auto modes = mode_changes();
    CHECK(modes.size() == 1 && modes[0].first == 0 && modes[0].second == "push button on IN1, moving text",
          "expected only the push-button mode log");
    CHECK(log_time("firmware V7 (two faces, push-button build) - 100% brightness") == 0,
          "push-button boot line missing");
    CHECK(log_time("GPIO34 = push button (active-low, external pull-up). GPIO36 is not used") == 0,
          "input log line missing");
    CHECK(!g_frames.empty() && g_frames.front().front.bg == 'R' && g_frames.front().rear.bg == 'R' &&
              g_frames.front().front.top == 18,
          "the first frame must show centred ALTO on both faces");
    check_span(0, 2030, 'R', 'R');
    check_span(2030, 5030, 'G', 'R');
    check_span(5030, 8030, 'R', 'G');
    check_span(8030, 11000, 'G', 'R');
    const WordStats moving = word_stats(0, 11000);
    CHECK(moving.min_top == 12 && moving.max_top == 24 && moving.fault == 0,
          "motion spans y %d..%d with %d fault frames", moving.min_top, moving.max_top, moving.fault);
    CHECK(log_time("Front SIGA, rear ALTO") == 2030 && log_time("Front ALTO, rear SIGA") == 5030 &&
              log_time("Front SIGA, rear ALTO", 5040) == 8030,
          "face changes logged at %u, %u and %u ms", log_time("Front SIGA, rear ALTO"),
          log_time("Front ALTO, rear SIGA"), log_time("Front SIGA, rear ALTO", 5040));
    CHECK(count_logs("Both ALTO") == 0, "a release showed ALTO on both faces");
    check_common();
}

void scenario_button_tap_and_bounce()
{
    start("Push button: a 20 ms tap is ignored and a bouncy press counts once",
          button({{1000, 1020}, {3000, 3010}, {3020, 3400}, {3410, 3415}}));
    run_board(ESP_RST_POWERON, 6000);
    check_span(0, 3050, 'R', 'R');
    check_span(3050, 6000, 'G', 'R');
    CHECK(count_logs("Front SIGA, rear ALTO") == 1 && count_logs("Front ALTO, rear SIGA") == 0,
          "expected exactly one swap");
    check_common();
}

void scenario_button_held_at_power_up()
{
    start("Push button: a press held through start-up does not count",
          button({{0, 2000}, {4000, 4200}}));
    run_board(ESP_RST_POWERON, 6000);
    check_span(0, 4030, 'R', 'R');
    check_span(4030, 6000, 'G', 'R');
    check_common();
}

void scenario_button_stuck()
{
    start("Push button: a press held 5 s shows FALLA until released, then both ALTO",
          button({{1000, 1200}, {3000, 12000}, {14000, 14200}}));
    run_board(ESP_RST_POWERON, 16000);
    check_span(1030, 3030, 'G', 'R');
    check_span(3030, 8030, 'R', 'G');
    check_faces(8030, 'K', 'K');
    const Frame* falla = frame_at(8030);
    CHECK(falla && falla->front.top == 18, "FALLA text missing at 8.03 s");
    check_faces(9020, 'K', 'K');
    check_faces(9030, 'R', 'R');
    CHECK(log_time("FALLA: button held for 5000 ms") == 8030, "held-press FALLA logged at %u",
          log_time("FALLA: button held for 5000 ms"));
    const WordStats held = word_stats(8030, 14030);
    CHECK(held.siga == 0 && held.rear_siga == 0 && held.fault > 0, "SIGA shown after the held press");
    check_span(12030, 14030, 'R', 'R');
    CHECK(log_time("Both ALTO. Press the button for front SIGA") == 12030,
          "release after the held press logged at %u",
          log_time("Both ALTO. Press the button for front SIGA"));
    check_span(14030, 16000, 'G', 'R');
    check_common();
}

void scenario_button_cut_cable()
{
    start("Push button: a cut cable reads as a released button, so the faces stay",
          button({{1000, 1200}}));
    run_board(ESP_RST_POWERON, 20000);
    check_span(1030, 20000, 'G', 'R');
    CHECK(log_time("SIN SEÑAL") == NONE && log_time("FALLA") == NONE,
          "a single input reported a fault for a released button");
    check_common();
}

void scenario_button_reboot_starts_on_alto()
{
    start("Push button: a watchdog reboot starts again with ALTO on both faces",
          button({{1000, 1200}, {5000, 5200}}));
    run_board(ESP_RST_POWERON, 3000);
    check_faces(2990, 'G', 'R');
    run_board(ESP_RST_TASK_WDT, 7000);
    check_span(3000, 5030, 'R', 'R');
    check_span(5030, 7000, 'G', 'R');
    check_common();
}
#endif

void write_ppm(const std::string& path, const std::vector<uint8_t>& pixels)
{
    FILE* f = std::fopen(path.c_str(), "wb");
    std::fprintf(f, "P6\n%d %d\n255\n", VIRT_WIDTH, VIRT_HEIGHT);
    std::fwrite(pixels.data(), 1, pixels.size(), f);
    std::fclose(f);
}

} // namespace

int main(int argc, char** argv)
{
#ifdef CONFIG_SIGA_ALTO_INPUT_BUTTON
    scenario_button_presses();
    scenario_button_tap_and_bounce();
    scenario_button_held_at_power_up();
    scenario_button_stuck();
    scenario_button_cut_cable();
    scenario_button_reboot_starts_on_alto();
#else
    scenario_interlock_and_taps();
    scenario_loss_of_signal();
#endif
#ifdef CONFIG_SIGA_ALTO_ENABLE_DEMOS
    scenario_cycle();
    scenario_timed_modes_continue();
    scenario_stuck();
    scenario_held_through_reset();
    scenario_bounce();
    scenario_recovery_returns_to_interlock();
    scenario_signal_loss_overrides_demo();
#endif
#ifndef CONFIG_SIGA_ALTO_INPUT_BUTTON
    scenario_falla_across_reset();
    scenario_recovery_at_changeover();
#endif
    scenario_watchdog_setup_fault();

    if (argc > 1) {
        for (const auto& [key, pixels] : g_unique) {
            std::string name = key;
            std::replace(name.begin(), name.end(), ' ', '_');
            write_ppm(std::string(argv[1]) + "/" + name + ".ppm", pixels);
        }
    }
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
