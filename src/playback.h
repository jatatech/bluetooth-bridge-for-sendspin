#pragma once

#include "audio.h"
#include <atomic>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace audio {
constexpr uint32_t bluetooth = 1, speaker = 2, outputs = bluetooth | speaker;

struct Queue {
    static constexpr size_t depth = 96;
    StaticQueue_t control{};
    QueueHandle_t handle = nullptr;
    Cursor cursor; // Private to this output's reader.

    bool create(size_t slots = depth) {
        auto *storage = static_cast<uint8_t *>(heap_caps_malloc(sizeof(Block) * slots,
                                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!storage) return false;
        handle = xQueueCreateStatic(slots, sizeof(Block), storage, &control);
        if (!handle) heap_caps_free(storage);
        return handle != nullptr;
    }

    size_t read(uint32_t epoch, uint8_t *out, size_t capacity, TickType_t wait, uint32_t &credit) {
        size_t n = 0;
        credit = 0;
        if (cursor.block.epoch != epoch) cursor.offset = cursor.block.count;
        while (n + sizeof(Frame) <= capacity) {
            if (cursor.empty()) {
                if (xQueueReceive(handle, &cursor.block, wait) != pdTRUE) break;
                wait = 0;
                cursor.offset = 0;
                // A reset can wake a blocked reader with the *new* stream's
                // first block. Leave it in the cursor for the next read.
                if (cursor.block.epoch != epoch) break;
            }
            n += cursor.take(out + n, (capacity - n) / sizeof(Frame), credit) * sizeof(Frame);
        }
        return n;
    }
};

// Low bits encode the current outputs. A new generation retires late reads
// (including in-flight I2S writes) without ever waiting on a Bluetooth pull.
class Playback {
    Queue bt_;
#if BRIDGE_TOUCH
    Queue spk_;
#endif
    Converter converter_; // Single producer.
    std::atomic<uint32_t> epoch_{0};
    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    uint32_t outstanding_ = 0;

public:
    bool create() {
#if BRIDGE_TOUCH
        // Leave room for a Bluetooth media tick arriving as a burst of
        // SBC pulls while I2S drains at a steady rate.
        if (!spk_.create(Queue::depth + 16)) return false;
#endif
        return bt_.create();
    }
    uint32_t epoch() const { return epoch_.load(); }

    // Called only by the main loop. Credit discarded frames for a hold or
    // route change. Sendspin clears its own progress on a true stream end.
    uint32_t reset(uint32_t routes) {
        const uint32_t next = (epoch() & ~outputs) + 4;
        portENTER_CRITICAL(&lock_);
        epoch_ = next;
        const uint32_t discarded = outstanding_;
        outstanding_ = 0;
        portEXIT_CRITICAL(&lock_);
        xQueueReset(bt_.handle);
#if BRIDGE_TOUCH
        xQueueReset(spk_.handle);
#endif
        epoch_ = next | routes;
        return discarded;
    }

    bool retire(uint32_t epoch, uint32_t frames) {
        portENTER_CRITICAL(&lock_);
        const bool current = epoch == epoch_.load() && frames <= outstanding_;
        if (current) outstanding_ -= frames;
        portEXIT_CRITICAL(&lock_);
        return current;
    }

    template<class Resync>
    size_t write(std::span<const uint8_t> data, unsigned input_rate, TickType_t budget, [[maybe_unused]] Resync resync) {
        const uint32_t current = epoch();
        if (!(current & outputs)) return 0;
        Queue *primary = &bt_;
#if BRIDGE_TOUCH
        if (!(current & bluetooth)) primary = &spk_;
#endif
        const auto start = xTaskGetTickCount();
        size_t consumed = 0;
        Block block{};
        while (data.size() >= sizeof(Frame)) {
            auto candidate = converter_;
            candidate.convert(block, current, data, input_rate);
            const size_t bytes = block.input * sizeof(Frame);
            portENTER_CRITICAL(&lock_);
            const bool valid = current == epoch_.load();
            if (valid) outstanding_ += block.input;
            portEXIT_CRITICAL(&lock_);
            if (!valid) break;
            const TickType_t elapsed = xTaskGetTickCount() - start;
            const TickType_t wait = elapsed < budget ? budget - elapsed : 0;
            if (xQueueSend(primary->handle, &block, wait) != pdTRUE) {
                // If reset won the race it already credited this reservation.
                if (!retire(current, block.input)) consumed += bytes;
                break;
            }
            converter_ = candidate;
            consumed += bytes;
            data = data.subspan(bytes);
#if BRIDGE_TOUCH
            if ((current & outputs) == outputs && epoch() == current &&
                xQueueSend(spk_.handle, &block, 0) != pdTRUE) {
                // Never stall the reference clock for the independent I2S clock.
                // Drop at most one old mirror block. Clearing the entire queue
                // and delay line would interrupt the speaker for hundreds of ms.
                Block stale;
                if (xQueueReceive(spk_.handle, &stale, 0) == pdTRUE) resync();
                xQueueSend(spk_.handle, &block, 0);
            }
#endif
            if (budget && xTaskGetTickCount() - start >= budget) break;
        }
        return consumed;
    }

    size_t read_bt(uint32_t epoch, uint8_t *dest, size_t bytes, uint32_t &credit) {
        return bt_.read(epoch, dest, bytes, 0, credit);
    }
#if BRIDGE_TOUCH
    size_t read_speaker(uint32_t epoch, uint8_t *dest, size_t bytes, TickType_t wait, uint32_t &credit) {
        return spk_.read(epoch, dest, bytes, wait, credit);
    }
#endif
};
} // namespace audio
