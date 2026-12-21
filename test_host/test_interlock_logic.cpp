// Host unit tests for main/interlock_logic.hpp (not part of the ESP-IDF build).
// Build and run on a PC:
//   g++ -std=c++17 -Wall -Wextra -Werror -I../main test_interlock_logic.cpp -o test_interlock_logic
//   ./test_interlock_logic

#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "interlock_logic.hpp"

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

// Contact states as the interlock and wiring produce them.
struct In {
    bool siga;
    bool alto;
};
constexpr In SIGA_IN{true, false};
constexpr In ALTO_IN{false, true};
constexpr In NONE_IN{false, false};
constexpr In BOTH_IN{true, true};

// Feeds samples every 10 ms, like the firmware's poll loop.
class Sim {
public:
    explicit Sim(uint32_t start_ms = 0) : now_(start_ms) {}

    // Holds `in` for `ms` milliseconds (sampled every 10 ms); returns the last display.
    Signal hold(In in, uint32_t ms)
    {
        Signal s = Signal::STOP;
        for (uint32_t t = 0; t < ms; t += 10) {
            s = step(in);
        }
        return s;
    }

    Signal step(In in)
    {
        last_ = logic_.update(in.siga, in.alto, now_);
        seen_.push_back(last_);
        now_ += 10;
        return last_;
    }

    bool saw(Signal s) const
    {
        for (Signal x : seen_) {
            if (x == s) return true;
        }
        return false;
    }

    void clear_seen() { seen_.clear(); }
    InterlockLogic& logic() { return logic_; }

private:
    InterlockLogic logic_;
    uint32_t now_;
    Signal last_ = Signal::STOP;
    std::vector<Signal> seen_;
};

void test_startup_both_open()
{
    std::puts("startup with both contacts open");
    Sim sim;
    expect(sim.hold(NONE_IN, 500) == Signal::STOP, "both faces stopped for the first 500 ms");
    expect(sim.step(NONE_IN) == Signal::SIN_SENAL, "SIN SENAL at 500 ms");
    expect(sim.step(ALTO_IN) == Signal::STOP, "ALTO resumes while the rear stays stopped");
    expect(!sim.logic().fault_latched(), "nothing latched");
}

void test_startup_siga()
{
    std::puts("startup with SIGA closed");
    Sim sim;
    expect(sim.step(SIGA_IN) == Signal::STOP, "0 ms: both ALTO");
    expect(sim.step(SIGA_IN) == Signal::STOP, "10 ms: both ALTO");
    expect(sim.step(SIGA_IN) == Signal::STOP, "20 ms: both ALTO");
    expect(sim.step(SIGA_IN) == Signal::SIGA, "30 ms: SIGA");
}

void test_startup_alto()
{
    std::puts("startup with ALTO closed");
    Sim sim;
    expect(sim.hold(ALTO_IN, 30) == Signal::STOP, "rear stays ALTO through 20 ms");
    expect(sim.step(ALTO_IN) == Signal::ALTO, "front ALTO confirmed at 30 ms");
    expect(sim.hold(ALTO_IN, 2000) == Signal::ALTO, "front ALTO stays confirmed");
    expect(!sim.saw(Signal::SIGA) && !sim.saw(Signal::SIN_SENAL) && !sim.saw(Signal::FALLA),
           "only ALTO for 2 s");
}

void test_alto_to_siga_with_gap()
{
    std::puts("normal ALTO -> SIGA with a 20 ms break-before-make gap");
    Sim sim;
    sim.hold(ALTO_IN, 200);
    sim.clear_seen();
    expect(sim.hold(NONE_IN, 20) == Signal::STOP, "gap stops both faces");
    expect(sim.hold(SIGA_IN, 30) == Signal::STOP, "first 30 ms of SIGA stops both faces");
    expect(sim.step(SIGA_IN) == Signal::SIGA, "then SIGA");
    expect(!sim.saw(Signal::SIN_SENAL) && !sim.saw(Signal::FALLA), "no fault screen");
}

void test_siga_to_alto_with_overlap()
{
    std::puts("normal SIGA -> ALTO with a 20 ms make-before-break overlap");
    Sim sim;
    expect(sim.hold(SIGA_IN, 200) == Signal::SIGA, "SIGA before");
    sim.clear_seen();
    expect(sim.step(BOTH_IN) == Signal::STOP, "both stopped on the first overlapping sample");
    sim.hold(BOTH_IN, 10);
    expect(sim.hold(ALTO_IN, 30) == Signal::STOP, "rear stays stopped while ALTO qualifies");
    expect(sim.step(ALTO_IN) == Signal::ALTO, "steady ALTO confirms the new direction");
    expect(!sim.saw(Signal::SIGA) && !sim.saw(Signal::FALLA), "no SIGA, no FALLA");
}

void test_siga_bounce()
{
    std::puts("SIGA contact bouncing as it closes");
    Sim sim;
    sim.hold(ALTO_IN, 100);
    sim.clear_seen();
    const In bounce[] = {SIGA_IN, NONE_IN, SIGA_IN, NONE_IN, SIGA_IN, SIGA_IN, NONE_IN};
    for (const In& in : bounce) {
        sim.step(in);
    }
    expect(!sim.saw(Signal::SIGA), "no SIGA while bouncing");
    expect(sim.hold(SIGA_IN, 30) == Signal::STOP, "both stopped for 30 ms after the last bounce");
    expect(sim.step(SIGA_IN) == Signal::SIGA, "SIGA once steady");
}

void test_alto_bounce()
{
    std::puts("brief ALTO samples cannot make the rear show SIGA");
    Sim sim;
    sim.hold(SIGA_IN, 200);
    expect(sim.hold(ALTO_IN, 20) == Signal::STOP, "brief ALTO stops both faces");
    expect(sim.step(NONE_IN) == Signal::STOP, "open inputs reset the ALTO hold");
    expect(sim.hold(ALTO_IN, 30) == Signal::STOP, "fresh ALTO needs 30 ms");
    expect(sim.step(ALTO_IN) == Signal::ALTO, "ALTO confirms after the new hold");
}

void test_glitch_during_siga()
{
    std::puts("one noisy sample while SIGA");
    Sim sim;
    sim.hold(SIGA_IN, 200);
    expect(sim.step(NONE_IN) == Signal::STOP, "both stopped on the glitch");
    expect(sim.hold(SIGA_IN, 30) == Signal::STOP, "both stopped until SIGA is steady again");
    expect(sim.step(SIGA_IN) == Signal::SIGA, "SIGA again");
    expect(!sim.logic().fault_latched(), "glitch does not latch");
}

void test_stuck_siga_contact()
{
    std::puts("SIGA contact stuck closed, found when the interlock asks for ALTO");
    Sim sim;
    sim.hold(SIGA_IN, 200);
    // Interlock revokes: its ALTO contact closes, the stuck SIGA contact stays closed.
    expect(sim.step(BOTH_IN) == Signal::STOP, "both stopped on the first sample");
    expect(sim.hold(BOTH_IN, 490) == Signal::STOP, "both stopped until the discrepancy time");
    expect(sim.step(BOTH_IN) == Signal::FALLA, "FALLA at 500 ms");
    // The interlock grants again: ALTO opens, SIGA (stuck) closed looks valid...
    expect(sim.hold(SIGA_IN, 2000) == Signal::FALLA, "...but FALLA stays latched");
    expect(sim.hold(BOTH_IN, 2000) == Signal::FALLA, "stuck SIGA prevents ALTO-only");
    expect(sim.logic().fault_latched(), "latched");
}

void test_stuck_alto_contact()
{
    std::puts("ALTO contact stuck closed, found when the interlock grants SIGA");
    Sim sim;
    sim.hold(ALTO_IN, 200);
    sim.clear_seen();
    sim.hold(BOTH_IN, 500);
    expect(!sim.saw(Signal::SIGA), "never SIGA");
    expect(sim.step(BOTH_IN) == Signal::FALLA, "FALLA at 500 ms");
    expect(sim.hold(ALTO_IN, 2000) == Signal::FALLA, "latched on ALTO-only");
    expect(sim.hold(BOTH_IN, 2000) == Signal::FALLA, "stuck ALTO prevents SIGA-only");
}

void test_stuck_open_siga_contact()
{
    std::puts("SIGA contact that fails to close");
    Sim sim;
    sim.hold(ALTO_IN, 200);
    sim.clear_seen();
    expect(sim.hold(NONE_IN, 500) == Signal::STOP, "both ALTO first");
    expect(sim.step(NONE_IN) == Signal::SIN_SENAL, "then SIN SENAL");
    expect(sim.hold(ALTO_IN, 30) == Signal::STOP, "both stopped when the interlock returns to ALTO");
    expect(sim.step(ALTO_IN) == Signal::ALTO, "ALTO qualifies after signal returns");
    expect(!sim.saw(Signal::SIGA), "never SIGA");
    expect(!sim.logic().fault_latched(), "SIN SENAL does not latch");
}

void test_cable_cut_and_restored()
{
    std::puts("field cable cut during SIGA, then repaired");
    Sim sim;
    sim.hold(SIGA_IN, 200);
    expect(sim.step(NONE_IN) == Signal::STOP, "both ALTO at once");
    expect(sim.hold(NONE_IN, 2000) == Signal::SIN_SENAL, "SIN SENAL while cut");
    expect(sim.hold(SIGA_IN, 30) == Signal::STOP, "both stopped for 30 ms after the repair");
    expect(sim.step(SIGA_IN) == Signal::SIGA, "SIGA again");
}

void test_short_between_return_wires()
{
    std::puts("short between the SIGA and ALTO return wires");
    Sim sim;
    sim.hold(ALTO_IN, 200);
    sim.clear_seen();
    // Interlock grants: its SIGA contact feeds both inputs through the short.
    sim.hold(BOTH_IN, 500);
    expect(!sim.saw(Signal::SIGA), "never SIGA");
    expect(sim.step(BOTH_IN) == Signal::FALLA, "FALLA");
}

void test_just_under_discrepancy()
{
    std::puts("invalid combinations just shorter than the discrepancy time");
    Sim sim;
    sim.hold(ALTO_IN, 100);
    sim.clear_seen();
    sim.hold(NONE_IN, 490);
    sim.hold(ALTO_IN, 100);
    sim.hold(BOTH_IN, 490);
    sim.hold(ALTO_IN, 100);
    expect(!sim.saw(Signal::SIN_SENAL) && !sim.saw(Signal::FALLA), "no fault screen");
}

void test_clock_wraparound()
{
    std::puts("millisecond counter wrapping around");
    Sim sim(0xFFFFFFF0u); // wraps after two samples
    sim.step(SIGA_IN);
    sim.step(SIGA_IN);
    expect(sim.step(SIGA_IN) == Signal::STOP, "20 ms: both ALTO");
    expect(sim.step(SIGA_IN) == Signal::SIGA, "30 ms across the wrap: SIGA");
    Sim sim2(0xFFFFFF00u);
    expect(sim2.hold(NONE_IN, 500) == Signal::STOP, "both stopped before 500 ms across the wrap");
    expect(sim2.step(NONE_IN) == Signal::SIN_SENAL, "SIN SENAL at 500 ms across the wrap");
}

void test_force_fault()
{
    std::puts("forced fault (GPIO setup failed)");
    Sim sim;
    sim.hold(BOTH_IN, 510);
    sim.logic().force_fault();
    expect(sim.hold(SIGA_IN, 1010) == Signal::FALLA, "FALLA even with a valid SIGA");
    expect(sim.hold(ALTO_IN, 1010) == Signal::FALLA, "stays FALLA after a full cycle");
    expect(sim.logic().fault_latch() == FaultLatch::MANUAL_RESET, "setup fault cannot auto-clear");
}

void test_contact_fault_recovery()
{
    std::puts("contact fault clears after a full cycle in either order");
    Sim sim;
    expect(sim.hold(BOTH_IN, 510) == Signal::FALLA, "contact fault latched");
    expect(sim.hold(NONE_IN, 2000) == Signal::FALLA, "opening both contacts leaves FALLA latched");
    expect(sim.hold(SIGA_IN, 1010) == Signal::FALLA, "first qualified state alone leaves FALLA latched");
    expect(sim.hold(ALTO_IN, 700) == Signal::FALLA, "short ALTO does not qualify");
    expect(sim.step(NONE_IN) == Signal::FALLA, "both-open gap interrupts the ALTO dwell");
    expect(sim.hold(ALTO_IN, 1000) == Signal::FALLA, "stays FALLA through 990 ms of continuous ALTO");
    expect(sim.step(ALTO_IN) == Signal::ALTO, "clears to ALTO at 1000 ms");
    expect(!sim.logic().fault_latched(), "contact latch cleared");

    expect(sim.hold(BOTH_IN, 510) == Signal::FALLA, "can latch again after recovery");
    expect(sim.hold(ALTO_IN, 1010) == Signal::FALLA, "ALTO also qualifies first");
    expect(sim.hold(SIGA_IN, 1000) == Signal::FALLA, "stays FALLA through 990 ms of SIGA");
    expect(sim.step(SIGA_IN) == Signal::SIGA, "clears to SIGA at 1000 ms");
}

void test_recovery_allows_short_overlap()
{
    std::puts("short overlaps preserve the first qualified state and restart the current dwell");
    Sim sim(0xFFFFFA00u); // wraps during the 20 ms overlap
    sim.hold(BOTH_IN, 510);
    sim.hold(SIGA_IN, 1010);
    expect(sim.hold(BOTH_IN, 20) == Signal::FALLA, "20 ms changeover overlap alone cannot clear FALLA");
    expect(sim.hold(ALTO_IN, 700) == Signal::FALLA, "700 ms is too short");
    expect(sim.hold(BOTH_IN, 500) == Signal::FALLA, "both closed through 490 ms is below discrepancy");
    expect(sim.hold(ALTO_IN, 1000) == Signal::FALLA, "ALTO dwell restarted after the overlap");
    expect(sim.step(ALTO_IN) == Signal::ALTO, "SIGA qualification survived both short overlaps");
}

void test_recovery_restarts_on_discrepancy()
{
    std::puts("a new confirmed discrepancy discards the first qualified state");
    Sim sim;
    sim.hold(BOTH_IN, 510);
    sim.hold(SIGA_IN, 1010);
    expect(sim.hold(BOTH_IN, 510) == Signal::FALLA, "overlap reaches the 500 ms discrepancy threshold");
    expect(sim.hold(ALTO_IN, 1010) == Signal::FALLA, "ALTO is now the first qualified state");
    expect(sim.hold(SIGA_IN, 1010) == Signal::SIGA, "a fresh full cycle clears FALLA");
}

// Random input histories checked against a straightforward reference of the
// rules, with uneven sample spacing.
void test_random_against_reference()
{
    std::puts("random histories against a reference model");
    std::mt19937 rng(12345);
    const InterlockTiming timing{};
    long steps = 0;
    int recoveries = 0;
    for (int run = 0; run < 300; ++run) {
        InterlockLogic logic(timing);
        // Run both frequent transitions and long dwells that can qualify for recovery.
        const unsigned change_chance = run % 2 == 0 ? 8 : 32;
        uint32_t now = rng();
        In in = NONE_IN;
        bool have_pair = false;
        In pair{};
        uint32_t pair_since = 0;
        bool latched = false;
        bool saw_siga = false;
        bool saw_alto = false;
        for (int i = 0; i < 3000; ++i, ++steps) {
            // Inputs mostly stay put; sometimes change, briefly or for long.
            if (rng() % change_chance == 0) {
                switch (rng() % 4) {
                case 0: in = SIGA_IN; break;
                case 1: in = ALTO_IN; break;
                case 2: in = NONE_IN; break;
                default: in = BOTH_IN; break;
                }
            }
            if (!have_pair || in.siga != pair.siga || in.alto != pair.alto) {
                have_pair = true;
                pair = in;
                pair_since = now;
            }
            const uint32_t age = now - pair_since;
            Signal expected = Signal::STOP;
            if (pair.siga && pair.alto && age >= timing.discrepancy_ms) {
                latched = true;
                saw_siga = saw_alto = false;
            }
            if (latched && pair.siga != pair.alto && age >= timing.recovery_confirm_ms) {
                saw_siga |= pair.siga;
                saw_alto |= pair.alto;
                if (saw_siga && saw_alto) {
                    latched = false;
                    ++recoveries;
                }
            }
            if (latched) {
                expected = Signal::FALLA;
            } else if (pair.siga != pair.alto && age >= timing.signal_confirm_ms) {
                expected = pair.siga ? Signal::SIGA : Signal::ALTO;
            } else if (!pair.siga && !pair.alto && age >= timing.discrepancy_ms) {
                expected = Signal::SIN_SENAL;
            }

            const Signal got = logic.update(in.siga, in.alto, now);
            if (got != expected) {
                expect(false, "run " + std::to_string(run) + " step " + std::to_string(i) +
                                  ": got " + name(got) + ", expected " + name(expected));
                return;
            }
            if (got == Signal::SIGA) {
                expect(in.siga && !in.alto, "SIGA only shown on a valid SIGA input");
            }
            if (got == Signal::ALTO) {
                expect(!in.siga && in.alto, "the rear can show SIGA only on a valid ALTO input");
            }
            now += 1 + rng() % 25; // 1..25 ms between samples
        }
    }
    expect(recoveries > 0, "random runs include contact fault recovery");
    std::printf("  %ld random steps matched the reference (%d recoveries)\n", steps, recoveries);
}

} // namespace

int main()
{
    test_startup_both_open();
    test_startup_siga();
    test_startup_alto();
    test_alto_to_siga_with_gap();
    test_siga_to_alto_with_overlap();
    test_siga_bounce();
    test_alto_bounce();
    test_glitch_during_siga();
    test_stuck_siga_contact();
    test_stuck_alto_contact();
    test_stuck_open_siga_contact();
    test_cable_cut_and_restored();
    test_short_between_return_wires();
    test_just_under_discrepancy();
    test_clock_wraparound();
    test_force_fault();
    test_contact_fault_recovery();
    test_recovery_allows_short_overlap();
    test_recovery_restarts_on_discrepancy();
    test_random_against_reference();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
