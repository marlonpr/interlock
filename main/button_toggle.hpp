#pragma once

// Push-button toggle for the push-button build (CONFIG_SIGA_ALTO_INPUT_BUTTON).
// Plain C++17 with no ESP-IDF calls, so it can be unit-tested on a PC (see
// test_host/).
//
// One simple momentary push button (normally open) takes the SIGA contact's
// place: +12 V -> button -> IN1 -> GPIO34. IN2 is not used. The firmware gives
// InterlockLogic the button and its complement, so its SIGA result means
// "pressed, steady for 30 ms" and its ALTO result "released, steady for 30 ms".
// This class turns those results into what the faces show:
//
//   - Both faces show ALTO from start-up until the first press.
//   - The first press shows front SIGA and rear ALTO. Each later press swaps
//     the two faces. A press counts once, and only after a release that was
//     steady for 30 ms, so contact bounce, a press held through start-up and
//     the press that completes a FALLA recovery never count. While the button
//     moves, the faces stay as they are.
//   - A press held for stuck_ms (a stuck button, or the button's two wires
//     shorted together) shows FALLA until the button is released, then ALTO
//     on both faces until the next press.
//   - FALLA from the input decision (a setup fault, or one kept through a
//     reboot) also returns both faces to ALTO.
//
// With one wire to the button, a cut cable reads as a released button: the
// faces keep their last state.

#include <cstdint>

#include "interlock_logic.hpp"

namespace siga_alto {

struct ButtonTiming {
    uint32_t stuck_ms = 5000; // a press held this long shows FALLA until it is released
};

class ButtonToggle {
public:
    explicit ButtonToggle(ButtonTiming timing = {}) : timing_(timing) {}

    // input: InterlockLogic's result for this poll. now_ms may wrap around.
    // Returns the display decision: SIGA = front SIGA and rear ALTO, ALTO =
    // front ALTO and rear SIGA, STOP = ALTO on both faces, or FALLA.
    Signal update(Signal input, uint32_t now_ms)
    {
        if (input == Signal::SIN_SENAL || input == Signal::FALLA) {
            reset();
            return input;
        }
        if (input == Signal::ALTO) {
            armed_ = true;
            pressing_ = false;
            stuck_ = false;
        } else if (input == Signal::SIGA) {
            if (!pressing_) {
                pressing_ = true;
                press_since_ms_ = now_ms;
                if (armed_) {
                    armed_ = false;
                    faces_ = faces_ == Faces::FRONT_SIGA ? Faces::REAR_SIGA : Faces::FRONT_SIGA;
                }
            }
            if (!stuck_ && now_ms - press_since_ms_ >= timing_.stuck_ms) {
                stuck_ = true;
                armed_ = false;
                faces_ = Faces::BOTH_ALTO;
            }
        }
        if (stuck_) {
            return Signal::FALLA;
        }
        switch (faces_) {
        case Faces::FRONT_SIGA:
            return Signal::SIGA;
        case Faces::REAR_SIGA:
            return Signal::ALTO;
        case Faces::BOTH_ALTO:
            break;
        }
        return Signal::STOP;
    }

    // True while a press held for stuck_ms shows FALLA.
    bool stuck() const { return stuck_; }

private:
    enum class Faces : uint8_t { BOTH_ALTO, FRONT_SIGA, REAR_SIGA };

    void reset()
    {
        faces_ = Faces::BOTH_ALTO;
        armed_ = false;
        pressing_ = false;
        stuck_ = false;
    }

    ButtonTiming timing_;
    Faces faces_ = Faces::BOTH_ALTO;
    bool armed_ = false;    // a steady release since the last counted press or reset
    bool pressing_ = false; // a steady press, and no steady release since
    bool stuck_ = false;    // the current press has been held for stuck_ms
    uint32_t press_since_ms_ = 0;
};

} // namespace siga_alto
