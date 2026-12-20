#pragma once

#include "driver/i2c_types.h"

namespace speaker {

// Initialise the onboard ES8389 codec and I2S TX task on the shared I2C bus.
bool begin(i2c_master_bus_handle_t i2c_bus);

// Enable or disable local speaker output (controls PA amp and PCM draining).
void set_enabled(bool enabled);
bool is_available();

// Set software volume (0-100).
void set_volume(int percent);

// Set delay line in milliseconds (0-1000) to align speaker with Bluetooth A2DP.
void set_delay_ms(int ms);

}  // namespace speaker
