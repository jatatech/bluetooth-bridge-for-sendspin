#pragma once

namespace bt {
struct Device {
    char address[18];
    char name[64];
};

// Call after NVS initialisation. Service retries from the main task.
void begin();
void loop();
// Main task, including before begin(). A disabled output retains its selection
// and allows discovery, but makes no connections until enabled.
void set_enabled(bool enabled);

// HTTP and UI tasks. Target changes are persisted by loop() before use.
// connect() returns whether the selection was accepted. See status() for errors.
bool scan();
bool connect(const char *address);
void forget();
const char *status();
int devices(Device *out, int capacity);
Device target();  // Empty address if there is no selection.
}  // namespace bt
