#pragma once

#include "driver/i2c_types.h"
#include "settings.h"

namespace ui {

struct Callbacks {
    const Settings *settings;
    bool (*online)();
    const char *(*hostname)();
    bool (*save_settings)(const Settings &next);
    void (*request_restart)();
};

// Main loop only. Commits an explicitly requested settings change off the UI task.
void service_save();

// Initialise the ST7262 RGB LCD, GT911 touch controller and LVGL 9 UI task on Core 1.
bool begin(i2c_master_bus_handle_t i2c_bus, const Callbacks &callbacks);

}  // namespace ui
