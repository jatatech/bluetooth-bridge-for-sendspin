#include "player.h"
#include "playback.h"
#include "esp_log.h"
#include "nvs.h"
#include "sendspin/client.h"
#include "sendspin/player_role.h"
#include <cstdio>
#include <string>
#include <utility>
#if BRIDGE_TOUCH
#include "speaker.h"
#include "driver/jpeg_decode.h"
#include "sendspin/artwork_role.h"
#include "sendspin/controller_role.h"
#include "sendspin/metadata_role.h"
#include <mutex>
#include <optional>
#endif

namespace player {
namespace {
using namespace sendspin;
constexpr char tag[] = "player";
constexpr size_t frame_bytes = sizeof(audio::Frame);
constexpr int out_rate = audio::rate;
constexpr int opus_rate = audio::opus_rate;
constexpr int initial_volume = BRIDGE_TOUCH ? 35 : 25;
constexpr uint16_t initial_output_delay_ms = 180;
constexpr int no_code = -1;

std::atomic<const char *> state{"Waiting for setup"};
std::atomic<int> code{no_code};
std::atomic<bool> pair_requested{false};
std::atomic<bool> bt_ready{false};
std::atomic<bool> flush_requested{false};
std::atomic<bool> holding{false};
std::atomic<int> gain{initial_volume};
PlayerRole *output = nullptr;
#if BRIDGE_TOUCH
// Audio callbacks hold this only while crediting a block. Never hold it
// across a client stop, task join, or network operation.
std::mutex output_mutex;
int local_volume = initial_volume;
bool local_muted = false;
#endif
std::string url;
std::unique_ptr<SendspinClient> client;
audio::Playback playback;
bool streaming = false; // Sendspin main loop only
uint32_t routes = 0;

void reset_audio(bool account) {
    const auto discarded = playback.reset(streaming ? routes : 0);
    if (discarded && account && output) output->notify_audio_played(discarded, SendspinClient::now_us());
}

#if BRIDGE_TOUCH
std::atomic<int> display_brightness{85};
std::optional<bool> group_playing; // Main loop only, scoped to the current connection.
std::atomic<bool> bt_enabled{true};
std::atomic<bool> spk_enabled{true};
std::atomic<int> spk_bt_delay_ms{500};
std::atomic<int> volume_request{-1};
std::atomic<bool> preferences_dirty{false};
std::atomic<uint32_t> mirror_drops{0};
ControllerRole *ctrl_role = nullptr; // Protected by meta_mutex across client changes.
nvs_handle_t prefs_nvs{};
std::mutex meta_mutex;
NowPlaying snapshot{};
// Artwork buffers guarded by art_mutex (decoded on artwork thread, displayed on LVGL thread).
std::mutex art_mutex;
jpeg_decoder_handle_t jpeg_dec = nullptr;
uint8_t *art_in_buf = nullptr;
size_t art_in_cap = 0;
uint8_t *art_out_buf = nullptr;
size_t art_out_cap = 0;
uint16_t art_w = 0;
uint16_t art_h = 0;
uint32_t art_ver = 0;
uint8_t *art_display_buf = nullptr;
uint16_t art_pending_w = 0;
uint16_t art_pending_h = 0;
bool art_pending_valid = false;
size_t art_stride = 0;

void copy_sv(char *dst, size_t dst_len, const std::optional<std::string_view> &sv) {
    if (!sv.has_value() || sv->empty()) {
        dst[0] = '\0';
        return;
    }
    const size_t n = std::min(dst_len - 1, sv->size());
    std::memcpy(dst, sv->data(), n);
    dst[n] = '\0';
}

bool ensure_jpeg_decoder() {
    if (jpeg_dec) return true;
    jpeg_decode_engine_cfg_t cfg{};
    cfg.intr_priority = 0;
    cfg.timeout_ms = 200;
    if (jpeg_new_decoder_engine(&cfg, &jpeg_dec) != ESP_OK) {
        ESP_LOGW(tag, "Failed to create HW JPEG decoder");
        jpeg_dec = nullptr;
        return false;
    }
    jpeg_decode_memory_alloc_cfg_t in_cfg{.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER};
    jpeg_decode_memory_alloc_cfg_t out_cfg{.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
    art_in_buf = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(128 * 1024, &in_cfg, &art_in_cap));
    art_out_buf = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(art_bytes, &out_cfg, &art_out_cap));
    art_display_buf = static_cast<uint8_t *>(heap_caps_malloc(art_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!art_in_buf || !art_out_buf || !art_display_buf) {
        heap_caps_free(art_in_buf);
        heap_caps_free(art_out_buf);
        heap_caps_free(art_display_buf);
        art_in_buf = art_out_buf = art_display_buf = nullptr;
        jpeg_del_decoder_engine(jpeg_dec);
        jpeg_dec = nullptr;
        ESP_LOGW(tag, "Out of memory for artwork buffers");
        return false;
    }
    return true;
}

void save_preferences() {
    if (!prefs_nvs ||
        nvs_set_u8(prefs_nvs, "out_bt", bt_enabled.load()) != ESP_OK ||
        nvs_set_u8(prefs_nvs, "out_spk", spk_enabled.load()) != ESP_OK ||
        nvs_set_u16(prefs_nvs, "spk_delay", spk_bt_delay_ms.load()) != ESP_OK ||
        nvs_set_u8(prefs_nvs, "brightness", display_brightness.load()) != ESP_OK ||
        nvs_commit(prefs_nvs) != ESP_OK)
        ESP_LOGE(tag, "Could not save touch preferences");
}
#endif

uint32_t selected_routes() {
#if BRIDGE_TOUCH
    return (bt_ready && bt_enabled ? audio::bluetooth : 0) |
           (spk_enabled && speaker::is_available() ? audio::speaker : 0);
#else
    return bt_ready ? audio::bluetooth : 0;
#endif
}

struct Bridge final : SendspinNetworkProvider, SendspinPersistenceProvider,
#if BRIDGE_TOUCH
                      MetadataRoleListener, ArtworkRoleListener, ControllerRoleListener,
#endif
                      SendspinClientListener, PlayerRoleListener {
    nvs_handle_t nvs{};
    bool network_up = false;
    bool needs_confirmation = false;
    bool storage_error = false;

    bool is_network_ready() override { return network_up; }

    std::optional<size_t> read_blob(std::string_view key, std::span<uint8_t> data) override {
        size_t size = data.size();
        auto err = nvs_get_blob(nvs, std::string(key).c_str(), data.data(), &size);
        if (err == ESP_OK) return size;
        if (err != ESP_ERR_NVS_NOT_FOUND) storage_error = true;
        return std::nullopt;
    }

    bool write_blob(std::string_view key, std::span<const uint8_t> data) override {
        if (storage_error || nvs_set_blob(nvs, std::string(key).c_str(), data.data(),
                                          data.size()) != ESP_OK || nvs_commit(nvs) != ESP_OK) {
            storage_error = true;
            return false;
        }
        return true;
    }

    void on_pairing_code(std::string_view digits, SendspinPairingCodeFormat) override {
        int value = 0;
        for (char c : digits) value = value * 10 + (c - '0');
        code = value;
    }
    void on_clear_pairing_code() override { code = no_code; }
    void on_open_pairing_window() override { needs_confirmation = true; }
    void on_close_pairing_window() override { needs_confirmation = false; }
    void on_hold_output() override {
        holding = true;
        gain = 0;
#if BRIDGE_TOUCH
        speaker::set_volume(0);
        std::lock_guard lock(art_mutex);
        ++art_ver;
#endif
        reset_audio(true);
    }
    void on_release_output() override {
        holding = false;
#if BRIDGE_TOUCH
        std::lock_guard lock(art_mutex);
        ++art_ver;
#endif
    }
    void on_stream_start() override {
        // An in-stream format announcement can precede the last old-format
        // write. The producer switches on actual PCM format, not this event.
        if (!streaming) {
            streaming = true;
            reset_audio(false);
        }
    }
    void on_stream_end() override {
        streaming = false;
        reset_audio(false);
    }

#if BRIDGE_TOUCH
    void on_group_state(const GroupState &changes) override {
        if (changes.playback_state)
            group_playing = *changes.playback_state == SendspinPlaybackState::PLAYING;
        if (changes.group_name) {
            std::lock_guard lock(meta_mutex);
            copy_sv(snapshot.group, sizeof(snapshot.group), changes.group_name);
        }
    }
    void on_controller_state(const ServerStateControllerObject &controller) override {
        const auto &commands = controller.supported_commands;
        auto supports = [&](SendspinControllerCommand command) {
            return std::find(commands.begin(), commands.end(), command) != commands.end();
        };
        std::lock_guard lock(meta_mutex);
        snapshot.can_play = supports(SendspinControllerCommand::PLAY);
        snapshot.can_pause = supports(SendspinControllerCommand::PAUSE);
        snapshot.can_prev = supports(SendspinControllerCommand::PREVIOUS);
        snapshot.can_next = supports(SendspinControllerCommand::NEXT);
        snapshot.can_volume = supports(SendspinControllerCommand::VOLUME);
        snapshot.can_switch = supports(SendspinControllerCommand::SWITCH);
        snapshot.group_volume = controller.volume;
        snapshot.group_muted = controller.muted;
    }
    void on_controller_state_clear() override { on_controller_state({}); }

    void on_track_metadata(const TrackMetadata &m) override {
        std::lock_guard lock(meta_mutex);
        copy_sv(snapshot.title, sizeof(snapshot.title), m.title);
        copy_sv(snapshot.artist, sizeof(snapshot.artist), m.artist);
        copy_sv(snapshot.album, sizeof(snapshot.album), m.album);
    }
    void on_metadata_clear() override {
        std::lock_guard lock(meta_mutex);
        snapshot.title[0] = snapshot.artist[0] = snapshot.album[0] = '\0';
    }

    void on_image_decode(uint8_t slot, const uint8_t *data, size_t length,
                         SendspinImageFormat format) override {
        if (slot != 0) return;
        {
            std::lock_guard lock(art_mutex);
            art_pending_valid = false;
        }
        if (format != SendspinImageFormat::JPEG || !data || !length) return;
        if (!ensure_jpeg_decoder() || length > art_in_cap) return;
        jpeg_decode_picture_info_t info{};
        if (jpeg_decoder_get_info(data, static_cast<uint32_t>(length), &info) != ESP_OK) return;
        if (!info.width || !info.height || info.width > art_size || info.height > art_size) return;
        std::memcpy(art_in_buf, data, length);
        jpeg_decode_cfg_t dec_cfg{};
        dec_cfg.output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
        dec_cfg.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
        uint32_t out_size = 0;
        if (jpeg_decoder_process(jpeg_dec, &dec_cfg, art_in_buf, static_cast<uint32_t>(length),
                                 art_out_buf, static_cast<uint32_t>(art_out_cap), &out_size) != ESP_OK) {
            return;
        }
        const size_t mcu = info.sample_method == JPEG_DOWN_SAMPLING_YUV420 ||
                           info.sample_method == JPEG_DOWN_SAMPLING_YUV422 ? 16 : 8;
        const size_t stride = ((info.width + mcu - 1) / mcu) * mcu * 2;
        if (out_size < stride * info.height) return;
        std::lock_guard lock(art_mutex);
        art_stride = stride;
        art_pending_w = info.width;
        art_pending_h = info.height;
        art_pending_valid = true;
    }

    void on_image_display(uint8_t slot, uint32_t) override {
        if (slot != 0) return;
        std::lock_guard lock(art_mutex);
        if (!art_pending_valid) {
            // A failed decode must not leave the previous track on screen.
            art_w = art_h = 0;
            ++art_ver;
            return;
        }
        // The hardware decoder may pad rows to the JPEG MCU width.
        const size_t row = size_t(art_pending_w) * 2;
        for (size_t y = 0; y < art_pending_h; ++y)
            std::memcpy(art_display_buf + y * row, art_out_buf + y * art_stride, row);
        art_w = art_pending_w;
        art_h = art_pending_h;
        art_pending_valid = false;
        ++art_ver;
    }
    void on_image_clear(uint8_t slot) override {
        if (slot != 0) return;
        std::lock_guard lock(art_mutex);
        art_pending_valid = false;
        art_w = art_h = 0;
        ++art_ver;
    }
#endif
    size_t on_audio_output(std::span<const uint8_t> data, const AudioFormat &format,
                           uint32_t timeout_ms) override {
        if (format.channels != 2 || format.bits_per_sample != 16 ||
            (format.sample_rate != out_rate && format.sample_rate != opus_rate)) return 0;
        return playback.write(data, format.sample_rate, pdMS_TO_TICKS(timeout_ms), [] {
#if BRIDGE_TOUCH
            ++mirror_drops;
#endif
        });
    }
} bridge;

bool panel_requested() {
#if BRIDGE_TOUCH
    // A speaker temporarily disconnected or still booting isn't an opt-out.
    return !spk_enabled && !bt_enabled;
#else
    return false;
#endif
}

void add_audio() {
    PlayerRoleConfig audio;
    audio.audio_formats = {{SendspinCodecFormat::OPUS, 2, opus_rate, 16},
                           {SendspinCodecFormat::FLAC, 2, out_rate, 16},
                           {SendspinCodecFormat::PCM, 2, out_rate, 16}};
    audio.fixed_delay_us = 0;
    audio.initial_output_delay_ms = initial_output_delay_ms;
    audio.required_lead_time_ms = 550;
    audio.min_buffer_ms = 1000;
    const size_t min_pcm_quota =
        (static_cast<size_t>(audio.min_buffer_ms) * out_rate * frame_bytes / 1000) * 3 / 2 + 32768;
    audio.audio_buffer_capacity = std::max<size_t>(393216, min_pcm_quota);
    auto &role = client->add_player(std::move(audio));
    role.set_listener(&bridge);
    role.set_output_delay_adjustable(routes != audio::speaker);
#if BRIDGE_TOUCH
    role.update_volume(local_volume);
    role.update_muted(local_muted);
#else
    role.update_volume(initial_volume);
#endif
}

// Roles are negotiated at hello. Keep the same identity and pairing store,
// and re-register only when crossing between player and display-only mode.
void start_client(bool panel) {
    routes = panel ? 0 : selected_routes();
    SendspinClientConfig config;
    config.name = display_name;
    config.accept_inbound_connections = false;
    config.pairing_code_out_channels = {SendspinPairingCodeChannel::DISPLAY};
    config.pairing_code_formats = {SendspinPairingCodeFormat::DIGITS};
    client = std::make_unique<SendspinClient>(std::move(config));
    client->set_network_provider(&bridge);
    client->set_persistence_provider(&bridge);
    client->set_listener(&bridge);

    if (!panel) add_audio();
#if BRIDGE_TOUCH
    auto &meta = client->add_metadata({.album_artist = false, .artwork_url = false});
    meta.set_listener(&bridge);

    ArtworkRoleConfig art_cfg;
    art_cfg.preferred_formats = {{
        .source = SendspinImageSource::ALBUM,
        .format = SendspinImageFormat::JPEG,
        .width = art_size,
        .height = art_size,
    }};
    auto &art = client->add_artwork(std::move(art_cfg));
    art.set_listener(&bridge);

    auto &ctrl = client->add_controller();
    ctrl.set_listener(&bridge);
#endif
    client->set_available(panel || routes != 0);
    if (!client->start()) {
        state = "Sendspin startup failed";
        client.reset();
        return;
    }
#if BRIDGE_TOUCH
    {
        std::lock_guard lock(meta_mutex);
        snapshot.panel = panel;
        ctrl_role = client->controller();
    }
    std::lock_guard lock(output_mutex);
#endif
    output = client->player();
}

#if BRIDGE_TOUCH
void stop_client() {
    state = "Connecting";
    speaker::set_enabled(false);
    if (output) {
        local_volume = output->get_volume();
        local_muted = output->get_muted();
    }
    {
        std::lock_guard lock(output_mutex);
        output = nullptr;
    }
    {
        std::lock_guard lock(meta_mutex);
        ctrl_role = nullptr;
        snapshot = {};
    }
    streaming = false;
    reset_audio(false);
    client->stop();
    client.reset();
    group_playing.reset();
    volume_request = -1;
    gain = 0;
}
#endif

void credit_audio(uint32_t epoch, uint32_t frames, int64_t finish_us) {
#if BRIDGE_TOUCH
    std::lock_guard lock(output_mutex);
#endif
    if (output && playback.retire(epoch, frames))
        output->notify_audio_played(frames, finish_us);
}
} // namespace

void begin(const char *host, uint16_t port) {
#if BRIDGE_TOUCH
    if (nvs_open("touch_prefs", NVS_READWRITE, &prefs_nvs) == ESP_OK) {
        uint8_t v = 1;
        if (nvs_get_u8(prefs_nvs, "out_bt", &v) == ESP_OK) bt_enabled = v != 0;
        v = 1;
        if (nvs_get_u8(prefs_nvs, "out_spk", &v) == ESP_OK) spk_enabled = v != 0;
        if (nvs_get_u8(prefs_nvs, "brightness", &v) == ESP_OK)
            display_brightness = std::clamp<int>(v, min_brightness, 100);
        uint16_t d = 500;
        if (nvs_get_u16(prefs_nvs, "spk_delay", &d) == ESP_OK) spk_bt_delay_ms = std::clamp<int>(d, 0, 1000);
    }
    speaker::set_volume(initial_volume);
#endif
    if (!host || !*host) {
        state = "Set the Sendspin server address";
        return;
    }
    if (nvs_open("sendspin", NVS_READWRITE, &bridge.nvs) != ESP_OK) {
        state = "Cannot open Sendspin storage";
        return;
    }
    if (!playback.create()) {
        state = "Out of memory for audio";
        return;
    }
    url = "ws://" + std::string(host) + ":" + std::to_string(port) + "/sendspin";
    start_client(panel_requested());
}

void save_pending() {
#if BRIDGE_TOUCH
    if (preferences_dirty.exchange(false)) save_preferences();
#endif
}

void loop(bool online) {
    save_pending();
    if (url.empty()) return;
    static int64_t retry_at = 0;
    bridge.network_up = online;
#if BRIDGE_TOUCH
    if (client && panel_requested() != (output == nullptr) && !holding) {
        stop_client();
        retry_at = 0;
    }
#endif
    if (!client) {
        const auto now = SendspinClient::now_us();
        if (now < retry_at) return;
        start_client(panel_requested());
        if (!client) {
            retry_at = now + 3000000;
            return;
        }
    }
    auto *role = output;
    const auto next = role ? selected_routes() : 0;
    const bool flush = flush_requested.exchange(false);
    if (routes != next || (flush && (routes & audio::bluetooth))) {
        if ((routes == audio::speaker) != (next == audio::speaker))
            role->set_output_delay_adjustable(next != audio::speaker);
        routes = next;
        reset_audio(true);
    }
#if BRIDGE_TOUCH
    speaker::set_delay_ms(routes == audio::outputs ? spk_bt_delay_ms.load() : 0);
    speaker::set_enabled(routes & audio::speaker);
    if (auto n = mirror_drops.exchange(0)) ESP_LOGW(tag, "Dropped %u delayed speaker blocks", unsigned(n));
#endif
    const bool ready_now = !role || routes != 0;
    client->set_available(ready_now);
    if (pair_requested.exchange(false)) client->confirm_pairing_window();
    client->loop();
    const bool paired = client->is_paired();
    const bool connected = client->is_connected();
#if BRIDGE_TOUCH
    // A group can pause before a buffered stream ends. Use the stream
    // only until the server supplies a playback state for this session.
    const bool active = online && connected && paired;
    if (!active) group_playing.reset();
    const bool playing = active && (group_playing ? *group_playing : role && role->stream_info().has_value());
    const int requested = volume_request.exchange(-1);
    if (requested >= 0 && !client->is_output_held()) {
        if (role) role->update_volume(requested);
        if (active && snapshot.can_volume)
            client->controller()->send_command({.command = SendspinControllerCommand::VOLUME,
                                                .volume = static_cast<uint8_t>(requested)});
    }
    {
        std::lock_guard lock(meta_mutex);
        if (!active) snapshot.group[0] = '\0';
        snapshot.progress_ms = client->metadata()->get_track_progress_ms();
        snapshot.duration_ms = client->metadata()->get_track_duration_ms();
        snapshot.playing = playing;
    }
#else
    const bool playing = role->stream_info().has_value();
#endif
    gain = !role || role->get_muted() || client->is_output_held() ? 0 : role->get_volume();
#if BRIDGE_TOUCH
    speaker::set_volume(gain);
#endif

    const auto now = SendspinClient::now_us();
    if (!bridge.network_up) {
        retry_at = 0;
    } else if (connected) {
        retry_at = now + 3000000;
    } else if (now >= retry_at && !client->server_information()) {
        client->connect_to(url);
        retry_at = now + 30000000;
    }

    if (bridge.storage_error) state = "Sendspin storage error";
    else if (!bridge.network_up) state = "Waiting for Wi-Fi";
    else if (code != no_code) state = "Enter this code on the Sendspin server";
    else if (client->is_output_held()) state = "Pairing open";
    else if (bridge.needs_confirmation) state = "Allow pairing to continue";
    else if (!connected) state = "Connecting";
    else if (!paired) state = "Connected, pairing required";
    else if (!ready_now) state = BRIDGE_TOUCH ? "Paired, enable Speaker or Bluetooth" : "Paired, waiting for Bluetooth";
    else if (playing) state = "Playing";
    else state = "Ready";
}

void pair() { pair_requested = true; }
const char *status() { return state.load(); }

const char *pairing_code() {
    static thread_local char digits[7];
    int value = code.load();
    if (value == no_code) return "";
    std::snprintf(digits, sizeof(digits), "%06u", static_cast<unsigned>(value) % 1000000);
    return digits;
}

void set_ready(bool ready) {
    bt_ready = ready;
    if (!ready) flush_requested = true;
}

#if BRIDGE_TOUCH
void set_bt_output(bool enabled) {
    if (bt_enabled.exchange(enabled) != enabled) preferences_dirty = true;
}
bool bt_output() { return bt_enabled.load(); }
void set_speaker_output(bool enabled) {
    if (spk_enabled.exchange(enabled) != enabled) preferences_dirty = true;
}
bool speaker_output() { return spk_enabled.load(); }
void set_bt_delay_ms(int ms) {
    ms = std::clamp(ms, 0, 1000);
    if (spk_bt_delay_ms.exchange(ms) != ms) preferences_dirty = true;
}
int bt_delay_ms() { return spk_bt_delay_ms.load(); }
void set_brightness(int percent) {
    percent = std::clamp(percent, min_brightness, 100);
    if (display_brightness.exchange(percent) != percent) preferences_dirty = true;
}
int brightness() { return display_brightness.load(); }
void set_volume(int percent) { volume_request = std::clamp(percent, 0, 100); }
int volume() {
    const int pending = volume_request.load();
    return pending >= 0 ? pending : gain.load();
}

static void command(SendspinControllerCommand action) {
    std::lock_guard lock(meta_mutex);
    if (ctrl_role && !holding) ctrl_role->send_command({.command = action});
}
void play() { command(SendspinControllerCommand::PLAY); }
void pause() { command(SendspinControllerCommand::PAUSE); }
void next() { command(SendspinControllerCommand::NEXT); }
void prev() { command(SendspinControllerCommand::PREVIOUS); }
void switch_group() { command(SendspinControllerCommand::SWITCH); }

bool held() { return holding.load(); }
NowPlaying now_playing() {
    std::lock_guard lock(meta_mutex);
    return held() ? NowPlaying{} : snapshot;
}

ArtworkFrame copy_artwork(uint8_t *dest, size_t capacity, uint32_t previous_version) {
    std::lock_guard lock(art_mutex);
    const size_t bytes = size_t(art_w) * art_h * 2;
    if (!bytes || bytes > capacity || !dest || held() || previous_version == art_ver)
        return {nullptr, 0, 0, art_ver};
    std::memcpy(dest, art_display_buf, bytes);
    return {dest, art_w, art_h, art_ver};
}

uint32_t audio_epoch() { return playback.epoch(); }
size_t read_speaker(uint8_t *out, size_t capacity, uint32_t timeout_ms, uint32_t &epoch, uint32_t &frames) {
    epoch = playback.epoch();
    const auto n = playback.read_speaker(epoch, out, capacity, pdMS_TO_TICKS(timeout_ms), frames);
    if (epoch & audio::bluetooth) frames = 0;
    if (!n && frames) {
        speaker_played(epoch, frames, SendspinClient::now_us());
        frames = 0;
    }
    return n;
}

void speaker_played(uint32_t epoch, uint32_t frames, int64_t finish_us) {
    if (frames) credit_audio(epoch, frames, finish_us);
}
#endif

int read(uint8_t *out, int bytes) {
    // Bluedroid is the only reader. Never wait for the decoder, even during teardown.
    static int64_t tick_origin_us = 0;
    static int64_t tick_frames = 0;
    static int64_t last_call_us = 0;
    static uint32_t last_epoch = 0;
    if (bytes < 0) flush_requested = true;
    if (!out || bytes <= 0) return 0;
    const auto epoch = playback.epoch();
    if (!(epoch & audio::bluetooth) || !bt_ready || flush_requested) {
        std::memset(out, 0, bytes);
        return bytes;
    }

    const auto now = SendspinClient::now_us();
    if (last_epoch != epoch) {
        last_epoch = epoch;
        tick_origin_us = now;
        tick_frames = 0;
        last_call_us = now;
    }

    if (tick_frames >= out_rate) {
        const int64_t whole_secs = tick_frames / out_rate;
        tick_origin_us += whole_secs * 1000000;
        tick_frames -= whole_secs * out_rate;
    }
    const int64_t next_frame_us = tick_origin_us + tick_frames * 1000000 / out_rate;
    const bool new_tick = !tick_origin_us || (now - last_call_us >= 5000);
    if (!tick_origin_us || next_frame_us < now - 250000 || next_frame_us > now + 250000) {
        tick_origin_us = now;
        tick_frames = 0;
    } else if (new_tick) {
        const int64_t error_us = now - next_frame_us;
        const int64_t slew_us = std::clamp<int64_t>(error_us / 16, -500, 500);
        tick_origin_us += slew_us;
    }
    last_call_us = now;

    const size_t requested = bytes - bytes % frame_bytes;
    uint32_t source = 0;
    const size_t taken = playback.read_bt(epoch, out, requested, source);
    const int level = gain.load();
    if (!level || epoch != playback.epoch()) std::memset(out, 0, bytes);
    else {
        std::memset(out + taken, 0, bytes - taken);
        if (level < 100) {
            for (size_t i = 0; i < taken; i += 2) {
                int16_t sample;
                std::memcpy(&sample, out + i, sizeof(sample));
                sample = static_cast<int16_t>(sample * level / 100);
                std::memcpy(out + i, &sample, sizeof(sample));
            }
        }
    }
    if (source) {
        const int64_t finish = tick_origin_us + (tick_frames + int64_t(taken / frame_bytes)) * 1000000 / out_rate;
        credit_audio(epoch, source, finish);
    }
    tick_frames += requested / frame_bytes;
    return bytes;
}

}  // namespace player
