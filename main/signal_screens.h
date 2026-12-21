#pragma once

// SIGA/ALTO and the white fault text. One frame contains both faces.

#include <cstdint>

namespace signal_screens {

enum class Screen : uint8_t { ALTO, SIGA, SIN_SENAL, FALLA };

// Height of a SIGA/ALTO word in pixels (5x7 font scaled 4x vertically).
inline constexpr int WORD_GLYPH_HEIGHT = 7 * 4;

// word_y is measured from each face's top edge. Fault text is always centered.
void show_frame(Screen front, Screen rear, int word_y);

} // namespace signal_screens
