#pragma once

namespace updates {
struct Snapshot {
    char current[32];
    char latest[32];
    char message[128];
    int progress;
    const char *state;
    bool online;
};

Snapshot snapshot();
void begin();
bool poll(bool online);
bool check();
bool install(const char *version);
bool reserve_restart();
void cancel_restart();
}
