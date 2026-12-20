#pragma once

#include <cstddef>
#include <cstdint>

namespace player {

// Display name only. Sendspin identity comes from the stored keypair.
inline constexpr const char *display_name =
    BRIDGE_TOUCH ? "Touch Bridge for Sendspin" : "Bluetooth Bridge for Sendspin";

#if BRIDGE_TOUCH
// Keep decoder, display and the Sendspin request on one MCU-aligned size.
constexpr uint16_t art_size = 352;
static_assert(art_size % 16 == 0);
constexpr size_t art_bytes = size_t(art_size) * art_size * 2;
constexpr int min_brightness = 5;

struct NowPlaying {
    char title[128];
    char artist[128];
    char album[128];
    uint32_t progress_ms;
    uint32_t duration_ms;
    bool playing;
    bool can_play, can_pause, can_prev, can_next;
    bool panel, can_switch, can_volume;
    uint8_t group_volume;
    bool group_muted;
    char group[65];
};

struct ArtworkFrame {
    const uint8_t *rgb565;
    uint16_t width;
    uint16_t height;
    uint32_t version;
};

#endif

// Call begin once after NVS and the station interface are initialised.
void begin(const char *host, uint16_t port);
void loop(bool online);

// Bluetooth task. A negative length flushes pending PCM.
void set_ready(bool ready);
int read(uint8_t *out, int bytes);

void pair();
const char *status();
const char *pairing_code();
void save_pending();
#if BRIDGE_TOUCH
uint32_t audio_epoch();
size_t read_speaker(uint8_t *out, size_t capacity, uint32_t timeout_ms, uint32_t &epoch, uint32_t &source_frames);
void speaker_played(uint32_t epoch, uint32_t source_frames, int64_t finish_us);
bool held();
// Output routing toggles (persisted in NVS).
void set_bt_output(bool enabled);
bool bt_output();
void set_speaker_output(bool enabled);
bool speaker_output();
void set_bt_delay_ms(int ms);
int bt_delay_ms();
void set_brightness(int percent);
int brightness();

// Controls & state (safe from HTTP or LVGL UI task).
void set_volume(int percent);
int volume();
void play();
void pause();
void next();
void prev();
void switch_group();
NowPlaying now_playing();

ArtworkFrame copy_artwork(uint8_t *dest, size_t capacity, uint32_t previous_version);
#endif
}  // namespace player
