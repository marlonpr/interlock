// Host unit tests for main/button_toggle.hpp driven through main/interlock_logic.hpp,
// as the push-button build runs them (not part of the ESP-IDF build).
// Build and run on a PC:
//   g++ -std=c++17 -Wall -Wextra -Werror -I../main test_button_toggle.cpp -o test_button_toggle
//   ./test_button_toggle

#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "button_toggle.hpp"
#include "interlock_logic.hpp"

using siga_alto::ButtonToggle;
using siga_alto::FaultLatch;
using siga_alto::InterlockLogic;
using siga_alto::InterlockTiming;
using siga_alto::Signal;

namespace {

int g_failures = 0;
int g_checks = 0;

const char* name(Signal s)
{
    switch (s) {
    case Signal::STOP: return "STOP";
    case Signal::ALTO: return "ALTO";
    case Signal::SIGA: return "SIGA";
    case Signal::SIN_SENAL: return "SIN_SENAL";
    case Signal::FALLA: return "FALLA";
    }
    return "?";
}

void expect(bool ok, const std::string& what)
{
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("  FAIL: %s\n", what.c_str());
    }
}

void expect_eq(Signal got, Signal want, const std::string& what)
{
    expect(got == want, what + ": got " + name(got) + ", expected " + name(want));
}

constexpr bool PRESSED = true;
constexpr bool RELEASED = false;

// What the display shows. SIGA and ALTO are the front word; the rear shows
// the other one. STOP is ALTO on both faces.
bool siga_on_a_face(Signal s)
{
    return s == Signal::SIGA || s == Signal::ALTO;
}

// The firmware's pair: InterlockLogic judges the button and its complement,
// and ButtonToggle picks the faces, sampled every 10 ms like the poll loop.
class Board {
public:
    explicit Board(uint32_t start_ms = 0, FaultLatch retained = FaultLatch::NONE)
        : logic_(InterlockTiming{}, retained), now_(start_ms) {}

    Signal step(bool pressed)
    {
        last_ = toggle_.update(logic_.update(pressed, !pressed, now_), now_);
        seen_.push_back(last_);
        now_ += 10;
        return last_;
    }

    Signal hold(bool pressed, uint32_t ms)
    {
        Signal s = last_;
        for (uint32_t t = 0; t < ms; t += 10) {
            s = step(pressed);
        }
        return s;
    }

    bool saw(Signal s) const
    {
        for (Signal x : seen_) {
            if (x == s) return true;
        }
        return false;
    }

    bool saw_siga() const
    {
        for (Signal x : seen_) {
            if (siga_on_a_face(x)) return true;
        }
        return false;
    }

    void forget() { seen_.clear(); }
    void force_fault() { logic_.force_fault(); }
    Signal last() const { return last_; }
    bool stuck() const { return toggle_.stuck(); }

private:
    InterlockLogic logic_;
    ButtonToggle toggle_;
    uint32_t now_;
    Signal last_ = Signal::STOP;
    std::vector<Signal> seen_;
};

void test_startup_released()
{
    std::puts("start-up with the button released shows ALTO on both faces");
    Board b;
    expect_eq(b.hold(RELEASED, 60000), Signal::STOP, "after a minute released");
    expect(!b.saw_siga(), "SIGA never appears before a press");
}

void test_presses_swap_the_faces()
{
    std::puts("the first press shows front SIGA, then each press swaps the faces");
    Board b;
    b.hold(RELEASED, 1000);
    expect_eq(b.hold(PRESSED, 30), Signal::STOP, "20 ms into the first press");
    expect_eq(b.hold(PRESSED, 10), Signal::SIGA, "30 ms into the first press");
    expect_eq(b.hold(PRESSED, 200), Signal::SIGA, "held press");
    b.forget();
    expect_eq(b.hold(RELEASED, 1000), Signal::SIGA, "after the first release");
    expect(!b.saw(Signal::STOP), "the faces do not flicker on release");
    b.hold(PRESSED, 150);
    expect_eq(b.hold(RELEASED, 1000), Signal::ALTO, "after the second press (rear SIGA)");
    b.hold(PRESSED, 150);
    expect_eq(b.hold(RELEASED, 1000), Signal::SIGA, "after the third press");
    b.hold(PRESSED, 150);
    expect_eq(b.hold(RELEASED, 1000), Signal::ALTO, "after the fourth press");
    expect(!b.saw(Signal::FALLA) && !b.saw(Signal::SIN_SENAL), "no fault during normal presses");
}

void test_short_press_and_bounce()
{
    std::puts("a press under 30 ms is ignored and bounce counts once");
    Board b;
    b.hold(RELEASED, 500);
    b.hold(PRESSED, 20);
    expect_eq(b.hold(RELEASED, 500), Signal::STOP, "after a 20 ms tap");
    for (int i = 0; i < 4; ++i) {
        b.hold(PRESSED, 10);
        b.hold(RELEASED, 10);
    }
    expect_eq(b.hold(PRESSED, 300), Signal::SIGA, "a bouncy press");
    b.forget();
    for (int i = 0; i < 4; ++i) {
        b.hold(RELEASED, 10);
        b.hold(PRESSED, 10);
    }
    expect_eq(b.hold(RELEASED, 500), Signal::SIGA, "a bouncy release");
    expect(!b.saw(Signal::STOP) && !b.saw(Signal::ALTO), "a bouncy release neither flickers nor swaps");
}

void test_held_at_startup()
{
    std::puts("a press held through start-up does not count");
    Board b;
    expect_eq(b.hold(PRESSED, 3000), Signal::STOP, "held from power-up");
    expect_eq(b.hold(RELEASED, 500), Signal::STOP, "released");
    b.hold(PRESSED, 100);
    expect_eq(b.hold(RELEASED, 100), Signal::SIGA, "the next press counts");
}

void test_stuck_press()
{
    std::puts("a press held 5 s shows FALLA until released, then ALTO on both faces");
    Board b;
    b.hold(RELEASED, 500);
    b.hold(PRESSED, 100);
    b.hold(RELEASED, 500);
    expect_eq(b.hold(PRESSED, 40), Signal::ALTO, "the second press swaps the faces at 30 ms");
    expect_eq(b.hold(PRESSED, 4990), Signal::ALTO, "held 4990 ms after it counted");
    expect(!b.stuck(), "not stuck before 5 s");
    expect_eq(b.hold(PRESSED, 10), Signal::FALLA, "held 5 s after it counted");
    expect(b.stuck(), "stuck at 5 s");
    expect_eq(b.hold(PRESSED, 60000), Signal::FALLA, "still held a minute later");
    expect_eq(b.hold(RELEASED, 30), Signal::FALLA, "20 ms after the release");
    expect_eq(b.hold(RELEASED, 10), Signal::STOP, "30 ms after the release");
    expect_eq(b.hold(RELEASED, 1000), Signal::STOP, "released");
    b.hold(PRESSED, 100);
    expect_eq(b.hold(RELEASED, 100), Signal::SIGA, "the next press shows front SIGA");
}

void test_shorted_wires_read_as_held()
{
    std::puts("shorted button wires read as a held press: FALLA after 5 s");
    Board b;
    b.hold(RELEASED, 500);
    b.hold(PRESSED, 100);
    expect_eq(b.hold(RELEASED, 500), Signal::SIGA, "front SIGA before the short");
    b.forget();
    expect_eq(b.hold(PRESSED, 600000), Signal::FALLA, "ten minutes shorted");
    expect(b.saw(Signal::ALTO), "the short first counts as a press");
    expect_eq(b.hold(RELEASED, 1000), Signal::STOP, "after the short is cleared");
}

void test_cut_cable_reads_as_released()
{
    std::puts("a cut cable reads as a released button: the faces stay as they are");
    Board b;
    b.hold(RELEASED, 500);
    b.hold(PRESSED, 100);
    expect_eq(b.hold(RELEASED, 600000), Signal::SIGA, "ten minutes with the cable cut");
    expect(!b.saw(Signal::SIN_SENAL) && !b.saw(Signal::FALLA), "a single input cannot see the cut");
}

void test_forced_fault()
{
    std::puts("a setup fault keeps FALLA whatever the button does");
    Board b;
    b.force_fault();
    b.hold(RELEASED, 1000);
    for (int i = 0; i < 5; ++i) {
        b.hold(PRESSED, 1100);
        b.hold(RELEASED, 1100);
    }
    expect_eq(b.last(), Signal::FALLA, "after five long presses");
    expect(!b.saw_siga(), "SIGA never shown");
}

void test_retained_fault()
{
    std::puts("a FALLA kept through a reboot clears after a 1 s press and a 1 s release");
    {
        Board b(0, FaultLatch::CONTACTS);
        expect_eq(b.hold(PRESSED, 3000), Signal::FALLA, "retained, held from start-up");
        expect_eq(b.hold(RELEASED, 1000), Signal::FALLA, "released for 990 ms");
        expect_eq(b.hold(RELEASED, 10), Signal::STOP, "released for 1 s: recovered");
        expect(!b.saw_siga(), "no SIGA before recovery");
        b.hold(PRESSED, 100);
        expect_eq(b.hold(RELEASED, 100), Signal::SIGA, "the next press shows front SIGA");
    }
    {
        Board b(0, FaultLatch::CONTACTS);
        expect_eq(b.hold(RELEASED, 3000), Signal::FALLA, "retained, released");
        expect_eq(b.hold(PRESSED, 1000), Signal::FALLA, "pressed for 990 ms");
        expect_eq(b.hold(PRESSED, 10), Signal::STOP, "pressed for 1 s: recovered without a swap");
        expect_eq(b.hold(RELEASED, 500), Signal::STOP, "released after recovery");
        b.hold(PRESSED, 100);
        expect_eq(b.hold(RELEASED, 100), Signal::SIGA, "the next press shows front SIGA");
    }
}

void test_clock_wraparound()
{
    std::puts("presses and the stuck timer work across the 32-bit clock wrap");
    Board b(0xFFFFFF00u);
    b.hold(RELEASED, 100);
    b.hold(PRESSED, 100);
    expect_eq(b.hold(RELEASED, 100), Signal::SIGA, "first press across the wrap");
    expect_eq(b.hold(PRESSED, 40), Signal::ALTO, "second press");
    expect_eq(b.hold(PRESSED, 4990), Signal::ALTO, "held 4990 ms after it counted");
    expect_eq(b.hold(PRESSED, 10), Signal::FALLA, "held 5 s after it counted");
}

// Driven directly, without InterlockLogic: the class contract for FALLA from
// the input decision, which in this build can only arrive at start-up.
void test_input_fault_resets_the_toggle()
{
    std::puts("FALLA from the input decision clears the faces, the arming and the press");
    {
        ButtonToggle t;
        t.update(Signal::ALTO, 0);
        expect_eq(t.update(Signal::SIGA, 100), Signal::SIGA, "first press");
        t.update(Signal::ALTO, 200);
        expect_eq(t.update(Signal::FALLA, 300), Signal::FALLA, "input FALLA");
        expect_eq(t.update(Signal::STOP, 400), Signal::STOP, "after FALLA, changing");
        expect_eq(t.update(Signal::SIGA, 500), Signal::STOP, "a press with no release since FALLA");
        expect_eq(t.update(Signal::ALTO, 600), Signal::STOP, "released");
        expect_eq(t.update(Signal::SIGA, 700), Signal::SIGA, "the next press shows front SIGA");
    }
    {
        ButtonToggle t;
        t.update(Signal::ALTO, 0);
        t.update(Signal::SIGA, 100);
        expect_eq(t.update(Signal::FALLA, 1000), Signal::FALLA, "input FALLA during a press");
        expect_eq(t.update(Signal::SIGA, 1100), Signal::STOP, "press continues after FALLA");
        expect_eq(t.update(Signal::SIGA, 6000), Signal::STOP, "4.9 s after FALLA ended");
        expect_eq(t.update(Signal::SIGA, 6100), Signal::FALLA, "5 s after FALLA ended");
    }
}

// A reference model, written from the rules rather than the class: the
// input decision is mapped to button events, presses since the last fault are
// counted, and the front word follows from that count.
class Reference {
public:
    Signal step(Signal input, uint32_t now)
    {
        if (input == Signal::SIN_SENAL || input == Signal::FALLA) {
            *this = Reference{};
            return input;
        }
        if (input == Signal::ALTO) {
            last_event_ = Event::RELEASE;
            held_long_ = false;
        } else if (input == Signal::SIGA && last_event_ != Event::PRESS) {
            if (last_event_ == Event::RELEASE) ++presses_;
            last_event_ = Event::PRESS;
            press_start_ = now;
        }
        if (input == Signal::SIGA && !held_long_ && now - press_start_ >= 5000) {
            held_long_ = true;
            presses_ = 0;
        }
        if (held_long_) return Signal::FALLA;
        if (presses_ == 0) return Signal::STOP;
        return presses_ % 2 == 1 ? Signal::SIGA : Signal::ALTO;
    }

private:
    enum class Event : uint8_t { NONE, RELEASE, PRESS };
    Event last_event_ = Event::NONE;
    int presses_ = 0;
    bool held_long_ = false;
    uint32_t press_start_ = 0;
};

void test_random_against_reference()
{
    std::puts("random button histories against a reference model");
    std::mt19937 rng(20261217);
    long steps = 0;
    int swaps = 0;
    int stuck = 0;
    int recoveries = 0;
    for (int run = 0; run < 400; ++run) {
        const bool retained = run % 10 == 0;
        InterlockLogic logic(InterlockTiming{}, retained ? FaultLatch::CONTACTS : FaultLatch::NONE);
        ButtonToggle toggle;
        Reference ref;
        uint32_t now = rng() % 2 ? 0 : 0xFFFF0000u + rng() % 0x10000;
        Signal previous = Signal::STOP;
        Signal previous_input = Signal::STOP;
        bool pressed = false;
        int hold_left = 0;
        for (int i = 0; i < 6000; ++i) {
            if (hold_left == 0) {
                const unsigned pick = rng() % 100;
                // Mostly presses and releases of human lengths, with bounce
                // and the odd long hold.
                pressed = pick >= 45;
                if (pick < 35) {
                    hold_left = 1 + static_cast<int>(rng() % 150);
                } else if (pick < 60) {
                    hold_left = 1 + static_cast<int>(rng() % 3); // bounce, either way
                } else if (pick < 96) {
                    hold_left = 3 + static_cast<int>(rng() % 60);
                } else {
                    hold_left = 90 + static_cast<int>(rng() % 610); // 0.9-7 s
                }
            }
            --hold_left;
            const Signal input = logic.update(pressed, !pressed, now);
            const Signal got = toggle.update(input, now);
            const Signal want = ref.step(input, now);
            ++steps;
            if (got != want) {
                expect(false, std::string("run ") + std::to_string(run) + " step " + std::to_string(i) +
                                  ": got " + name(got) + ", reference " + name(want));
                break;
            }
            // Independent of both models: no SIN SEÑAL from a single input,
            // no SIGA during FALLA, and no SIGA straight from a FALLA screen.
            expect(input != Signal::SIN_SENAL, "SIN SEÑAL from the button and its complement");
            if (input == Signal::FALLA) {
                expect(!siga_on_a_face(got), "SIGA shown during FALLA");
            }
            if (previous == Signal::FALLA && got != Signal::FALLA) {
                expect(!siga_on_a_face(got), "SIGA straight after FALLA");
            }
            swaps += got != previous && siga_on_a_face(got) && siga_on_a_face(previous);
            stuck += got == Signal::FALLA && previous != Signal::FALLA && input != Signal::FALLA;
            recoveries += previous_input == Signal::FALLA && input != Signal::FALLA;
            previous = got;
            previous_input = input;
            now += 10;
        }
    }
    expect(swaps > 1000, "random runs include many swaps");
    expect(stuck > 50, "random runs include presses held for 5 s");
    expect(recoveries > 10, "random runs include recoveries from a retained FALLA");
    std::printf("  %ld random steps matched the reference (%d swaps, %d held presses, %d recoveries)\n",
                steps, swaps, stuck, recoveries);
}

} // namespace

int main()
{
    test_startup_released();
    test_presses_swap_the_faces();
    test_short_press_and_bounce();
    test_held_at_startup();
    test_stuck_press();
    test_shorted_wires_read_as_held();
    test_cut_cable_reads_as_released();
    test_forced_fault();
    test_retained_fault();
    test_clock_wraparound();
    test_input_fault_resets_the_toggle();
    test_random_against_reference();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
