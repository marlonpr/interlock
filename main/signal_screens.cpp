#include "signal_screens.h"

#include <cstddef>
#include <string_view>

#include "font5x7.h"
#include "led_panel.h"

namespace signal_screens {
namespace {

static_assert(FONT5x7_CHAR_H * 4 == WORD_GLYPH_HEIGHT, "WORD_GLYPH_HEIGHT must match the 5x7 font");
static_assert(VIRT_HEIGHT == 2 * FACE_HEIGHT, "the display must contain two equal faces");

struct TextStyle {
    int scale_x;
    int scale_y;
    int bold_extra_x;
    int letter_gap;
};

// SIGA/ALTO: the original demo style, 11 x 28 px letters.
constexpr TextStyle WORD_STYLE{2, 4, 1, 4};
// Fault text: no bold and tighter spacing, so five letters fit in 64 px (58 px).
constexpr TextStyle FAULT_LINE_STYLE{2, 3, 0, 2};   // two lines of 21 px
constexpr TextStyle FAULT_SINGLE_STYLE{2, 4, 0, 2}; // one line, as tall as ALTO

// "~" in two rows (bit 0 = upper row, bit 1 = lower row), the same shape as the
// font's own tilde, drawn above the N of "Ñ".
constexpr uint8_t TILDE_COLUMNS[FONT5x7_CHAR_W] = {0b10, 0b01, 0b01, 0b10, 0b01};
constexpr int TILDE_ROW_HEIGHT = 2;
constexpr int TILDE_CLEARANCE = 1; // blank rows between the tilde and the letter

struct Letter {
    char base;  // ASCII glyph to draw
    bool tilde; // draw a tilde above it ("Ñ")
};

// Decodes the letter at text[i] and advances i. Handles ASCII and UTF-8 "Ñ".
Letter next_letter(std::string_view text, std::size_t& i)
{
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c == 0xC3 && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0x91) {
        i += 2;
        return {'N', true};
    }
    ++i;
    if (c < FONT5x7_FIRST || c > FONT5x7_LAST) {
        return {'?', false};
    }
    return {static_cast<char>(c), false};
}

int letter_count(std::string_view text)
{
    int count = 0;
    for (std::size_t i = 0; i < text.size();) {
        next_letter(text, i);
        ++count;
    }
    return count;
}

int glyph_width(const TextStyle& style)
{
    return FONT5x7_CHAR_W * style.scale_x + style.bold_extra_x;
}

int text_width(std::string_view text, const TextStyle& style)
{
    const int count = letter_count(text);
    return count == 0 ? 0 : count * (glyph_width(style) + style.letter_gap) - style.letter_gap;
}

int text_height(const TextStyle& style)
{
    return FONT5x7_CHAR_H * style.scale_y;
}

// Draws text centred horizontally, with the top of the letters at y.
void draw_text_centered(std::string_view text, int y, const TextStyle& style,
                        uint8_t r, uint8_t g, uint8_t b)
{
    const int block_w = style.scale_x + style.bold_extra_x;
    const int tilde_top = y - TILDE_CLEARANCE - 2 * TILDE_ROW_HEIGHT;
    int x = (VIRT_WIDTH - text_width(text, style)) / 2;

    for (std::size_t i = 0; i < text.size();) {
        const Letter letter = next_letter(text, i);
        const uint8_t* glyph = FONT5x7[letter.base - FONT5x7_FIRST];
        for (int col = 0; col < FONT5x7_CHAR_W; ++col) {
            const int px = x + col * style.scale_x;
            for (int row = 0; row < FONT5x7_CHAR_H; ++row) {
                if (glyph[col] & (1u << row)) {
                    fill_rect(px, y + row * style.scale_y, block_w, style.scale_y, r, g, b);
                }
            }
            if (letter.tilde) {
                for (int row = 0; row < 2; ++row) {
                    if (TILDE_COLUMNS[col] & (1u << row)) {
                        fill_rect(px, tilde_top + row * TILDE_ROW_HEIGHT, block_w, TILDE_ROW_HEIGHT,
                                  r, g, b);
                    }
                }
            }
        }
        x += glyph_width(style) + style.letter_gap;
    }
}

void draw_word(bool siga, int face_y, int word_y)
{
    fill_rect(0, face_y, VIRT_WIDTH, FACE_HEIGHT, siga ? 0 : 255, siga ? 255 : 0, 0);
    draw_text_centered(siga ? "SIGA" : "ALTO", face_y + word_y, WORD_STYLE, 0, 0, 0);
}

void draw_fault(int face_y, std::string_view line1, std::string_view line2 = {})
{
    constexpr uint8_t WHITE = 255;
    fill_rect(0, face_y, VIRT_WIDTH, FACE_HEIGHT, 0, 0, 0);
    if (line2.empty()) {
        const int y = face_y + (FACE_HEIGHT - text_height(FAULT_SINGLE_STYLE)) / 2;
        draw_text_centered(line1, y, FAULT_SINGLE_STYLE, WHITE, WHITE, WHITE);
    } else {
        // Leave room between the lines for a tilde on the second line.
        constexpr int LINE_GAP = 2 * TILDE_ROW_HEIGHT + TILDE_CLEARANCE + 3;
        const int line_height = text_height(FAULT_LINE_STYLE);
        const int top = face_y + (FACE_HEIGHT - (2 * line_height + LINE_GAP)) / 2;
        draw_text_centered(line1, top, FAULT_LINE_STYLE, WHITE, WHITE, WHITE);
        draw_text_centered(line2, top + line_height + LINE_GAP, FAULT_LINE_STYLE, WHITE, WHITE, WHITE);
    }
}

void draw_face(Screen screen, int face_y, int word_y)
{
    switch (screen) {
    case Screen::ALTO:
    case Screen::SIGA:
        draw_word(screen == Screen::SIGA, face_y, word_y);
        break;
    case Screen::SIN_SENAL:
        draw_fault(face_y, "SIN", "SEÑAL");
        break;
    case Screen::FALLA:
        draw_fault(face_y, "FALLA");
        break;
    }
}

} // namespace

void show_frame(Screen front, Screen rear, int word_y)
{
    draw_face(front, 0, word_y);
    draw_face(rear, FACE_HEIGHT, word_y);
    swap_buffers();
}

} // namespace signal_screens
