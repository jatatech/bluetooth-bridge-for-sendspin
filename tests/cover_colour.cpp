#include "cover_colour.h"
#include "player.h"

#include <array>
#include <cassert>

int main() {
    using ui::cover_colour;
    assert(cover_colour(nullptr, 0, 0) == 0x304A63);
    const uint8_t white[] = {0xff, 0xff};
    const uint8_t black[] = {0, 0};
    assert(cover_colour(white, 1, 1) == 0x686A6F);
    assert(cover_colour(black, 1, 1) == 0x0E1015);

    // Lettering and margins should not wash out a colourful subject.
    const uint8_t red[] = {0xff, 0xff, 0, 0xf8, 0, 0};
    assert(cover_colour(red, 3, 1) == 0x681015);
    const uint8_t green[] = {0xe0, 0x07};
    assert(cover_colour(green, 1, 1) == 0x0E6A15);
    std::array<uint8_t, player::art_bytes> blue{};
    for (size_t i = 0; i < blue.size(); i += 2) blue[i] = 0x1f;
    assert(cover_colour(blue.data(), player::art_size, player::art_size) == 0x0E106F);
    assert(cover_colour(blue.data(), 351, 173) == 0x0E106F);
}
