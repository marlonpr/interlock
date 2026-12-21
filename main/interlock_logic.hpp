#pragma once

// Two-input SIGA/ALTO decision logic. Plain C++17 with no ESP-IDF calls, so
// it can be unit-tested on a PC (see test_host/).
//
// The interlock drives two independent voltage-free contacts:
//   SIGA contact: closes only while passage is granted.
//   ALTO contact: closes only while passage is refused.
// A confirmed exclusive state selects the front indication. The display
// mirrors that state on the rear. A transition or invalid pair stops both faces.
//
//   SIGA    ALTO    Decision
//   closed  open    SIGA, once stable for signal_confirm_ms
//   open    closed  ALTO, once stable for signal_confirm_ms
//   open    open    ALTO at once; SIN SEÑAL after discrepancy_ms (recovers by itself)
//   closed  closed  ALTO at once; FALLA after discrepancy_ms
//
// A single contact stuck closed shows up as "both closed" at the next state
// change the interlock makes. Contact FALLA clears after observing both
// exclusive contact states, each steady for recovery_confirm_ms.

#include <cstdint>

namespace siga_alto {

enum class Signal : uint8_t {
    STOP,      // both faces show ALTO while waiting for a confirmed state
    SIGA,      // confirmed front SIGA
    ALTO,      // confirmed front ALTO
    SIN_SENAL, // both contacts open for discrepancy_ms
    FALLA,     // both contacts closed for discrepancy_ms, or a forced fault; latched
};

enum class FaultLatch : uint8_t {
    NONE,
    CONTACTS,
    MANUAL_RESET, // setup or other faults that input changes cannot clear
};

struct InterlockTiming {
    uint32_t signal_confirm_ms = 30; // both exclusive states qualify for the same time
    uint32_t discrepancy_ms = 500;  // an invalid combination must last this long to be a fault
    uint32_t recovery_confirm_ms = 1000; // each exclusive state must be steady this long
};

class InterlockLogic {
public:
    explicit InterlockLogic(InterlockTiming timing = {}, FaultLatch retained = FaultLatch::NONE)
        : timing_(timing), fault_latch_(retained) {}

    // siga_closed / alto_closed: true while that contact is closed (its
    // optocoupler output reads LOW). now_ms may wrap around.
    Signal update(bool siga_closed, bool alto_closed, uint32_t now_ms)
    {
        const Pair pair = classify(siga_closed, alto_closed);
        if (!started_ || pair != pair_) {
            started_ = true;
            pair_ = pair;
            pair_since_ms_ = now_ms;
            pair_confirmed_ = false;
        }
        // Once confirmed, a combination stays confirmed until it changes, so a
        // wrapping clock cannot un-confirm it.
        if (!pair_confirmed_ && now_ms - pair_since_ms_ >= threshold_ms(pair_)) {
            pair_confirmed_ = true;
        }
        if (fault_latch_ == FaultLatch::NONE && pair_ == Pair::BOTH && pair_confirmed_) {
            fault_latch_ = FaultLatch::CONTACTS;
        }
        if (fault_latch_ == FaultLatch::CONTACTS) {
            update_recovery(now_ms);
        }
        if (fault_latched()) {
            return Signal::FALLA;
        }

        switch (pair_) {
        case Pair::SIGA_ONLY:
            return pair_confirmed_ ? Signal::SIGA : Signal::STOP;
        case Pair::ALTO_ONLY:
            return pair_confirmed_ ? Signal::ALTO : Signal::STOP;
        case Pair::NONE:
            return pair_confirmed_ ? Signal::SIN_SENAL : Signal::STOP;
        case Pair::BOTH:
            return Signal::STOP;
        }
        return Signal::STOP;
    }

    // Latch FALLA for a fault found outside the inputs, such as a failed GPIO setup.
    void force_fault() { fault_latch_ = FaultLatch::MANUAL_RESET; }

    bool fault_latched() const { return fault_latch_ != FaultLatch::NONE; }
    FaultLatch fault_latch() const { return fault_latch_; }

private:
    enum class Pair : uint8_t { NONE, SIGA_ONLY, ALTO_ONLY, BOTH };

    static Pair classify(bool siga_closed, bool alto_closed)
    {
        if (siga_closed && alto_closed) {
            return Pair::BOTH;
        }
        if (siga_closed) {
            return Pair::SIGA_ONLY;
        }
        return alto_closed ? Pair::ALTO_ONLY : Pair::NONE;
    }

    uint32_t threshold_ms(Pair pair) const
    {
        switch (pair) {
        case Pair::SIGA_ONLY:
        case Pair::ALTO_ONLY:
            return timing_.signal_confirm_ms;
        case Pair::NONE:
        case Pair::BOTH:
            return timing_.discrepancy_ms;
        }
        return 0;
    }

    void update_recovery(uint32_t now_ms)
    {
        // Only a confirmed discrepancy discards the first qualified state.
        // Brief overlaps and both-open gaps interrupt the current dwell.
        if (pair_ == Pair::BOTH) {
            if (pair_confirmed_) {
                recovery_first_ = Pair::NONE;
            }
            return;
        }
        if (pair_ == Pair::NONE || now_ms - pair_since_ms_ < timing_.recovery_confirm_ms) {
            return;
        }
        if (recovery_first_ == Pair::NONE) {
            recovery_first_ = pair_;
        } else if (recovery_first_ != pair_) {
            fault_latch_ = FaultLatch::NONE;
            recovery_first_ = Pair::NONE;
        }
    }

    InterlockTiming timing_;
    Pair pair_ = Pair::NONE;
    Pair recovery_first_ = Pair::NONE;
    uint32_t pair_since_ms_ = 0;
    bool started_ = false;
    bool pair_confirmed_ = false;
    FaultLatch fault_latch_;
};

} // namespace siga_alto
