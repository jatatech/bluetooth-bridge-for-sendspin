#include "playback.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

using namespace audio;
int main() {
    Playback player;
    assert(player.create());
    uint8_t pcm[2048]{}, out[512]{};
    unsigned resets = 0;
    auto resync = [&] { ++resets; };
    uint32_t credit = 0;
    auto read = [&](size_t bytes) {
        auto id = player.epoch();
        auto n = player.read_bt(id, out, bytes, credit);
        assert(player.retire(id, credit));
        return n;
    };
    player.reset(bluetooth);
    unsigned input = 0, rendered = 0;
    for (int i = 0; i < 40; ++i) {
        assert(player.write(pcm, opus_rate, 20, resync) == sizeof(pcm));
        size_t n;
        do {
            n = read(sizeof(out));
            input += credit;
            rendered += n / 4;
        } while (n);
    }
    assert(input == 20480 && rendered == 18816);
    assert(player.reset(bluetooth) == 0);

    // Queued 44.1 kHz samples retain their original credit after a 48 kHz write.
    assert(player.write(pcm, rate, 20, resync) == sizeof(pcm));
    assert(player.write(pcm, opus_rate, 20, resync) == sizeof(pcm));
    assert(read(512) == 512 && credit == 128);
    assert(read(20) == 20 && credit == 5);
    auto old = player.epoch();
    assert(player.reset(bluetooth) == 1024 - 133);
    assert(!player.retire(old, 10));
    assert(read(512) == 0);

    // Exactly one deadline, including at tick counter wrap.
    for (unsigned i = 0; i < Queue::depth / 4; ++i)
        assert(player.write(pcm, rate, 0, resync) == sizeof(pcm));
    assert(player.write(pcm, opus_rate, 0, resync) == 0);
    ticks = UINT32_MAX - 8;
    period = 10;
    const auto start = ticks;
    const auto bytes = player.write(pcm, opus_rate, 20, resync);
    assert(bytes > 0 && bytes < sizeof(pcm) && ticks - start == 20);
    period = 0;
    player.reset(0);
    assert(player.write(pcm, rate, 20, resync) == 0);

#if BRIDGE_TOUCH
    // Consecutive speaker streams with no BT callbacks, including stale DMA completion.
    for (int i = 0; i < 2; ++i) {
        player.reset(speaker);
        assert(player.write(pcm, rate, 20, resync) == sizeof(pcm));
        const auto id = player.epoch();
        assert(player.read_speaker(id, out, 512, 0, credit) == 512 && credit == 128);
        assert(player.reset(0) == 512);
        assert(!player.retire(id, credit));
    }
    player.reset(outputs);
    for (unsigned i = 0; i < Queue::depth + 16 + 1; ++i) {
        assert(player.write({pcm,512}, rate, 0, resync) == 512);
        assert(read(512) == 512 && credit == 128);
    }
    assert(resets == 1);
    for (unsigned i = 0; i < Queue::depth + 16; ++i)
        assert(player.read_speaker(player.epoch(), out, 512, 0, credit) == 512);
    assert(player.reset(0) == 0);
#endif

    // Splitting and retrying arbitrary chunks must produce identical samples.
    std::mt19937 rng(2026);
    std::vector<uint8_t> raw(48000 * 4), reference, split;
    for (auto &b : raw) b = static_cast<uint8_t>(rng());
    for (auto *dest : {&reference, &split}) {
        player.reset(bluetooth);
        size_t pos = 0, reported = 0;
        while (pos < raw.size()) {
            auto offer = dest == &split ? 4 * (1 + rng() % 2048) : raw.size();
            auto wrote = player.write({raw.data() + pos, std::min<size_t>(offer, raw.size()-pos)}, opus_rate, 0, resync);
            pos += wrote;
            auto got = read(4 * (1 + rng() % 128));
            reported += credit;
            dest->insert(dest->end(), out, out + got);
            assert(wrote || got || credit);
        }
        for (;;) {
            auto got = read(sizeof(out));
            reported += credit;
            if (!got) break;
            dest->insert(dest->end(), out, out + got);
        }
        assert(reported == 48000 && dest->size() == 44100 * 4);
        assert(player.reset(0) == 0);
    }
    assert(reference == split);
    std::printf("%s playback passed, 20480/20480 source frames, 18816 output frames\n",
                BRIDGE_TOUCH ? "Touch" : "Bluetooth");
}
