#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>

namespace audio {
constexpr unsigned rate = 44100;
constexpr unsigned opus_rate = 48000;
struct Frame { int16_t left, right; };
static_assert(sizeof(Frame) == 4);
constexpr size_t frames_per_block = 128;

// The consumer never has to infer the original rate from the most recent
// write. Even a block spanning two reads credits exactly its input count.
struct Block {
    uint32_t epoch;
    uint16_t input;
    uint16_t count;
    Frame samples[frames_per_block];

    uint32_t credit(size_t position) const {
        return count ? position * input / count : input;
    }
};

// Only the Sendspin producer advances this state, and only after a successful
// queue write. The position is in 1/147 input-frame units (48000/44100).
class Converter {
    uint32_t epoch_ = 0;
    unsigned rate_ = 0;
    int phase_ = 0;
    Frame previous_{};

public:
    void convert(Block &out, uint32_t epoch, std::span<const uint8_t> bytes, unsigned input_rate) {
        const size_t frames = bytes.size() / sizeof(Frame);
        out.epoch = epoch;
        out.count = out.input = 0;
        if (!frames) return;
        if (epoch != epoch_ || input_rate != rate_) {
            epoch_ = epoch;
            rate_ = input_rate;
            phase_ = 147;
        }
        if (input_rate == rate) {
            out.count = out.input = std::min(frames, frames_per_block);
            std::memcpy(out.samples, bytes.data(), out.count * sizeof(Frame));
            return;
        }
        while (out.input < frames && out.count < frames_per_block) {
            Frame next;
            std::memcpy(&next, bytes.data() + out.input * sizeof(Frame), sizeof(Frame));
            ++out.input;
            if (phase_ <= 147) {
                auto interpolate = [this](int a, int b) {
                    return static_cast<int16_t>(a + (b - a) * phase_ / 147);
                };
                out.samples[out.count++] = {interpolate(previous_.left, next.left),
                                            interpolate(previous_.right, next.right)};
                phase_ += 160;
            }
            phase_ -= 147;
            previous_ = next;
        }
    }
};

struct Cursor {
    Block block{};
    size_t offset = 0;
    bool empty() const { return offset == block.count; }
    size_t take(uint8_t *dest, size_t frames, uint32_t &source_frames) {
        const size_t n = std::min(frames, block.count - offset);
        std::memcpy(dest, block.samples + offset, n * sizeof(Frame));
        const auto before = offset ? block.credit(offset) : 0;
        offset += n;
        source_frames += block.credit(offset) - before;
        return n;
    }
};
} // namespace audio
