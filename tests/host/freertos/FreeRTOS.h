#pragma once
#include <cstdint>
// Deterministic single-threaded scheduler for the host playback tests.
using TickType_t = uint32_t;
inline TickType_t ticks = 0;
inline TickType_t xTaskGetTickCount() { return ticks; }
struct portMUX_TYPE {};
#define portMUX_INITIALIZER_UNLOCKED {}
inline void portENTER_CRITICAL(portMUX_TYPE *) {}
inline void portEXIT_CRITICAL(portMUX_TYPE *) {}
constexpr bool pdTRUE = true;
