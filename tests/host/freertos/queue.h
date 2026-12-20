#pragma once
#include "FreeRTOS.h"
#include <cstdlib>
#include <cstring>

struct StaticQueue_t {
    uint8_t *storage;
    size_t depth, bytes, head, count;
    ~StaticQueue_t() { std::free(storage); }
};
using QueueHandle_t = StaticQueue_t *;
inline QueueHandle_t xQueueCreateStatic(size_t depth, size_t bytes, uint8_t *storage, StaticQueue_t *q) {
    q->storage = storage;
    q->depth = depth;
    q->bytes = bytes;
    return q;
}

inline void xQueueReset(QueueHandle_t q) { q->head = q->count = 0; }
inline bool xQueueReceive(QueueHandle_t q, void *data, TickType_t wait) {
    if (!q->count) { ticks += wait; return false; }
    std::memcpy(data, q->storage + q->head * q->bytes, q->bytes);
    q->head = (q->head + 1) % q->depth;
    --q->count;
    return true;
}
// Optional consumer releases one block per period when a send has to wait.
inline TickType_t period = 0;
inline bool xQueueSend(QueueHandle_t q, const void *data, TickType_t wait) {
    if (q->count == q->depth) {
        if (!period || wait < period) { ticks += wait; return false; }
        ticks += period;
        q->head = (q->head + 1) % q->depth;
        --q->count;
    }
    auto tail = (q->head + q->count) % q->depth;
    std::memcpy(q->storage + tail * q->bytes, data, q->bytes);
    ++q->count;
    return true;
}
