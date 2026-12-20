#include "speaker.h"
#include "board.h"
#include "player.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8389_codec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace speaker {
namespace {

constexpr char tag[] = "speaker";
constexpr int sample_rate = 44100;
constexpr size_t frame_bytes = 4;
constexpr size_t chunk_bytes = 128 * frame_bytes;
constexpr int max_delay_ms = 1000;
constexpr size_t max_delay_bytes = sample_rate * max_delay_ms / 1000 * frame_bytes;
constexpr int64_t pa_grace_us = 150000;

i2s_chan_handle_t tx_chan = nullptr;
esp_codec_dev_handle_t codec_dev = nullptr;
TaskHandle_t task = nullptr;
std::atomic<bool> available{false};
std::atomic<bool> enabled{false};
std::atomic<int> volume{25};
std::atomic<int> delay_ms{0};
uint32_t dma_duration_us = 0;

// Only the speaker task accesses the PSRAM line. Indexing in bytes keeps
// wraparound copies contiguous. After a reset unread history is silence.
struct Delay {
    uint8_t *ring = nullptr;
    size_t pos = 0;
    size_t valid = 0;
    size_t length = 0;
    size_t remaining = 0;

    void reset() { pos = valid = remaining = 0; }

    void apply(uint8_t *pcm, size_t bytes, bool silence) {
        if (!ring || !length) return;
        remaining = silence ? remaining - std::min(remaining, bytes) : length;
        uint8_t scratch[chunk_bytes];
        while (bytes) {
            const size_t n = std::min(bytes, length - pos);
            if (valid == length) std::memcpy(scratch, ring + pos, n);
            std::memcpy(ring + pos, pcm, n);
            if (valid == length) std::memcpy(pcm, scratch, n);
            else {
                std::memset(pcm, 0, n);
                valid += n;
            }
            pos += n;
            if (pos == length) pos = 0;
            pcm += n;
            bytes -= n;
        }
    }
} delay;

// IDF 6.1 returns TX DMA occupancy for a null tuning config without
// changing the clock. This follows the hardware through producer stalls.
int64_t finish_time_us() {
    i2s_tuning_info_t info{};
    const bool measured = i2s_channel_tune_rate(tx_chan, nullptr, &info) == ESP_OK;
    return esp_timer_get_time() + dma_duration_us * (measured ? info.water_mark : 100) / 100;
}

void speaker_task(void *) {
    alignas(int16_t) uint8_t buf[chunk_bytes];
    uint32_t current_epoch = 0;
    int64_t last_submit = 0;
    bool pa_on = false;
    bool failed = false;
    auto amplifier = [&](bool on) {
        if (on != pa_on) {
            gpio_set_level(board::pa_ctrl, on);
            pa_on = on;
        }
    };
    while (true) {
        if (!enabled.load()) {
            amplifier(false);
            delay.reset();
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        uint32_t epoch = 0, frames = 0;
        // Wait briefly for the next block before inserting silence into the
        // delay line. DMA paces its tail at 128 frames per 2.9 ms descriptor.
        const uint32_t wait_ms = delay.remaining ? 2 : (pa_on ? pa_grace_us / 1000 : 500);
        size_t got = player::read_speaker(buf, sizeof(buf), wait_ms, epoch, frames);
        const size_t bytes = sample_rate * delay_ms.load() / 1000 * frame_bytes;
        if (current_epoch != epoch || bytes != delay.length) {
            delay.reset();
            current_epoch = epoch;
            delay.length = bytes;
        }
        if (!enabled.load() || epoch != player::audio_epoch()) {
            if (got) player::speaker_played(epoch, frames, esp_timer_get_time());
            continue;
        }
        const bool silence = got == 0;
        if (silence) {
            if (!delay.remaining) {
                if (esp_timer_get_time() - last_submit >= pa_grace_us) amplifier(false);
                continue;
            }
            got = std::min(sizeof(buf), delay.remaining);
            std::memset(buf, 0, got);
        }
        delay.apply(buf, got, silence);
        const int level = volume.load(std::memory_order_relaxed);
        if (!level) std::memset(buf, 0, got);
        else if (level < 100) {
            for (size_t i = 0; i < got; i += sizeof(int16_t)) {
                int16_t sample;
                std::memcpy(&sample, buf + i, sizeof(sample));
                sample = static_cast<int16_t>(sample * level / 100);
                std::memcpy(buf + i, &sample, sizeof(sample));
            }
        }
        if (!enabled.load() || epoch != player::audio_epoch()) {
            if (frames) player::speaker_played(epoch, frames, esp_timer_get_time());
            continue;
        }
        amplifier(true);
        if (esp_codec_dev_write(codec_dev, buf, static_cast<int>(got)) != ESP_CODEC_DEV_OK) {
            // This block was already dequeued. Retire it once, never replay
            // a potentially partial write or leave it in the sync estimate.
            if (frames) player::speaker_played(epoch, frames, esp_timer_get_time());
            if (!failed) ESP_LOGW(tag, "I2S write failed, dropping audio until recovery");
            failed = true;
            amplifier(false);
            delay.reset();
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        failed = false;
        last_submit = esp_timer_get_time();
        if (frames) player::speaker_played(epoch, frames, finish_time_us());
    }
}

}  // namespace

bool begin(i2c_master_bus_handle_t i2c_bus) {
    if (!i2c_bus) return false;

    gpio_config_t pa_cfg{};
    pa_cfg.pin_bit_mask = 1ULL << board::pa_ctrl;
    pa_cfg.mode = GPIO_MODE_OUTPUT;
    pa_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    pa_cfg.pull_down_en = GPIO_PULLDOWN_ENABLE;
    if (gpio_config(&pa_cfg) != ESP_OK || gpio_set_level(board::pa_ctrl, 0) != ESP_OK) {
        ESP_LOGE(tag, "Cannot initialise amplifier GPIO");
        return false;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(board::i2s_port, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_frame_num = chunk_bytes / frame_bytes;
    dma_duration_us = static_cast<uint64_t>(chan_cfg.dma_desc_num) * chan_cfg.dma_frame_num * 1000000 / sample_rate;
    if (i2s_new_channel(&chan_cfg, &tx_chan, nullptr) != ESP_OK) {
        ESP_LOGE(tag, "i2s_new_channel failed");
        return false;
    }

    i2s_std_config_t std_cfg{};
    std_cfg.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate);
    std_cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    std_cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.bclk = board::i2s_bclk;
    std_cfg.gpio_cfg.ws = board::i2s_ws;
    std_cfg.gpio_cfg.dout = board::i2s_dout;
    std_cfg.gpio_cfg.din = I2S_GPIO_UNUSED;
    if (i2s_channel_init_std_mode(tx_chan, &std_cfg) != ESP_OK || i2s_channel_enable(tx_chan) != ESP_OK) {
        ESP_LOGE(tag, "I2S init/enable failed");
        i2s_del_channel(tx_chan);
        return false;
    }

    audio_codec_i2s_cfg_t i2s_cfg{};
    i2s_cfg.port = board::i2s_port;
    i2s_cfg.tx_handle = tx_chan;
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);

    audio_codec_i2c_cfg_t i2c_cfg{};
    i2c_cfg.port = board::i2c_port;
    i2c_cfg.addr = static_cast<uint8_t>(board::es8389_i2c_addr_7bit << 1);
    i2c_cfg.bus_handle = i2c_bus;
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();

    es8389_codec_cfg_t es_cfg{};
    es_cfg.ctrl_if = ctrl_if;
    es_cfg.gpio_if = gpio_if;
    es_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    es_cfg.pa_pin = -1;  // Controlled directly via board::pa_ctrl
    es_cfg.use_mclk = false;
    es_cfg.hw_gain.pa_voltage = 5.0f;
    es_cfg.hw_gain.codec_dac_voltage = 3.3f;
    const audio_codec_if_t *codec_if = ctrl_if && gpio_if && data_if ? es8389_codec_new(&es_cfg) : nullptr;
    auto release = [&]() {
        if (codec_dev) esp_codec_dev_delete(codec_dev);
        if (codec_if) audio_codec_delete_codec_if(codec_if);
        if (gpio_if) audio_codec_delete_gpio_if(gpio_if);
        if (ctrl_if) audio_codec_delete_ctrl_if(ctrl_if);
        if (data_if) audio_codec_delete_data_if(data_if);
        i2s_chan_info_t info{};
        if (i2s_channel_get_info(tx_chan, &info) == ESP_OK && info.is_enabled) i2s_channel_disable(tx_chan);
        i2s_del_channel(tx_chan);
    };
    if (!codec_if) {
        ESP_LOGE(tag, "ES8389 codec init failed");
        release();
        return false;
    }

    esp_codec_dev_cfg_t dev_cfg{};
    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_OUT;
    dev_cfg.codec_if = codec_if;
    dev_cfg.data_if = data_if;
    codec_dev = esp_codec_dev_new(&dev_cfg);
    if (!codec_dev) {
        ESP_LOGE(tag, "esp_codec_dev_new failed");
        release();
        return false;
    }

    esp_codec_dev_sample_info_t fs{};
    fs.sample_rate = sample_rate;
    fs.channel = 2;
    fs.bits_per_sample = 16;
    if (esp_codec_dev_open(codec_dev, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(tag, "esp_codec_dev_open failed");
        release();
        return false;
    }
    esp_codec_dev_set_out_vol(codec_dev, 80);

    delay.ring = static_cast<uint8_t *>(heap_caps_malloc(max_delay_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!delay.ring) ESP_LOGW(tag, "No memory for speaker delay, using direct playback");
    if (xTaskCreatePinnedToCore(speaker_task, "speaker", 4096, nullptr, 5, &task, 1) != pdPASS) {
        ESP_LOGE(tag, "Cannot start speaker task");
        heap_caps_free(delay.ring);
        delay.ring = nullptr;
        release();
        return false;
    }
    available = true;
    ESP_LOGI(tag, "ES8389 speaker initialised (44.1 kHz stereo)");
    return true;
}

void set_enabled(bool on) {
    if (enabled.exchange(on) != on && available.load() && on) xTaskNotifyGive(task);
}
bool is_available() { return available.load(std::memory_order_relaxed); }
void set_volume(int percent) { volume.store(std::clamp(percent, 0, 100), std::memory_order_relaxed); }
void set_delay_ms(int ms) { delay_ms.store(std::clamp(ms, 0, max_delay_ms)); }

}  // namespace speaker
