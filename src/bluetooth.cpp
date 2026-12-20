#include "bluetooth.h"
#include "player.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>

#include "esp_a2dp_api.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_check.h"
#include "esp_gap_bt_api.h"
#include "esp_timer.h"
#include "nvs.h"

namespace bt {
namespace {
constexpr char tag[] = "a2dp";
constexpr int max_devices = 16;
struct Peer {
    esp_bd_addr_t mac;
    Device info;
};

enum class State { Starting, Idle, Scanning, Connecting, Retrying, Connected,
                   Streaming, Disconnecting, Forgetting, Failed };
std::mutex mutex;
State state = State::Starting;
Peer found[max_devices]{};
int count = 0;
Peer selected{};
// An empty address requests removal. Keep the existing selection in service
// until flash confirms the change, and accept only one operation at a time.
std::optional<Peer> pending_target;
bool enabled = true;
nvs_handle_t storage;
bool storage_error = false;
int64_t due = 0;
bool media_ready = false;

int64_t now_ms() { return esp_timer_get_time() / 1000; }

bool matches(const uint8_t *mac) {
    return selected.info.address[0] && memcmp(selected.mac, mac, ESP_BD_ADDR_LEN) == 0;
}

void set_address(Peer &peer) {
    snprintf(peer.info.address, sizeof(peer.info.address), ESP_BD_ADDR_STR, ESP_BD_ADDR_HEX(peer.mac));
}

void discover(esp_bt_gap_cb_param_t *param) {
    auto &result = param->disc_res;
    int index = 0;
    while (index < count && memcmp(found[index].mac, result.bda, ESP_BD_ADDR_LEN)) ++index;
    if (index == max_devices) return;
    Peer &peer = found[index];
    if (index == count) {
        ++count;
        peer = {};
        memcpy(peer.mac, result.bda, ESP_BD_ADDR_LEN);
        set_address(peer);
    }

    // The stack sometimes sends the device name separately after inquiry.
    for (int i = 0; i < result.num_prop; ++i) {
        const auto &prop = result.prop[i];
        if (!prop.val || prop.len <= 0) continue;
        auto *data = static_cast<uint8_t *>(prop.val);
        if (prop.type == ESP_BT_GAP_DEV_PROP_EIR) {
            uint8_t length = 0;
            auto *name = esp_bt_gap_resolve_eir_data(data, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &length);
            if (!name) name = esp_bt_gap_resolve_eir_data(data, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &length);
            if (!name || name + length > data + prop.len) continue;
            snprintf(peer.info.name, sizeof(peer.info.name), "%.*s", int(length), reinterpret_cast<char *>(name));
        } else if (prop.type == ESP_BT_GAP_DEV_PROP_BDNAME) {
            snprintf(peer.info.name, sizeof(peer.info.name), "%.*s", prop.len, reinterpret_cast<char *>(data));
        }
    }
}

bool pairing_allowed(const uint8_t *mac) {
    std::lock_guard lock(mutex);
    return enabled && state == State::Connecting && matches(mac);
}

void gap_event(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
        std::lock_guard lock(mutex);
        if (state == State::Scanning && !selected.info.address[0]) discover(param);
        break;
    }
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT: {
        std::lock_guard lock(mutex);
        if (state == State::Scanning && param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            state = selected.info.address[0] ? State::Retrying : State::Idle;
            due = 0;
        }
        break;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, pairing_allowed(param->cfm_req.bda));
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
        const bool accept = !param->pin_req.min_16_digit && pairing_allowed(param->pin_req.bda);
        esp_bt_gap_pin_reply(param->pin_req.bda, accept, accept ? 4 : 0, pin);
        break;
    }
    case ESP_BT_GAP_KEY_REQ_EVT:
        esp_bt_gap_ssp_passkey_reply(param->key_req.bda, false, 0);
        break;
    case ESP_BT_GAP_AUTH_CMPL_EVT: {
        auto &auth = param->auth_cmpl;
        std::lock_guard lock(mutex);
        if (!matches(auth.bda)) break;
        if (auth.stat != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGW(tag, "Pairing failed (status %d)", int(auth.stat));
        } else if (auth.device_name[0]) {
            strlcpy(selected.info.name, reinterpret_cast<const char *>(auth.device_name),
                    sizeof(selected.info.name));
        }
        break;
    }
    case ESP_BT_GAP_REMOVE_BOND_DEV_COMPLETE_EVT: {
        std::lock_guard lock(mutex);
        if (state == State::Forgetting && matches(param->remove_bond_dev_cmpl.bda)) {
            if (param->remove_bond_dev_cmpl.status != ESP_BT_STATUS_SUCCESS)
                ESP_LOGW(tag, "Target cleared but bond removal was not confirmed");
            selected = {};
            state = State::Idle;
        }
        break;
    }
    default: break;
    }
}

void audio_event(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param) {
    std::unique_lock lock(mutex);
    if (event == ESP_A2D_PROF_STATE_EVT && param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS) {
        state = selected.info.address[0] ? State::Retrying : State::Idle;
        due = 0;
    } else if (event == ESP_A2D_CONNECTION_STATE_EVT) {
        auto &link = param->conn_stat;
        if (!matches(link.remote_bda) || state == State::Forgetting) {
            lock.unlock();
            if (link.state == ESP_A2D_CONNECTION_STATE_CONNECTED)
                esp_a2d_source_disconnect(link.remote_bda);
            return;
        }
        if (link.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            player::set_ready(false);
            due = state == State::Disconnecting ? 0 : now_ms() + 8000;
            state = State::Retrying;
        } else if (link.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            // An outgoing attempt may finish after the output was turned off.
            state = enabled ? State::Connected : State::Disconnecting;
            media_ready = false;
            due = enabled ? now_ms() + 250 : 0;
        }
    } else if (state == State::Connected || state == State::Streaming) {
        if (event == ESP_A2D_AUDIO_STATE_EVT && matches(param->audio_stat.remote_bda)) {
            bool started = param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED;
            state = started ? State::Streaming : State::Connected;
            media_ready = false;
            due = now_ms() + 1000;
            player::set_ready(started);
        } else if (event == ESP_A2D_MEDIA_CTRL_ACK_EVT &&
                   param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY &&
                   param->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
            media_ready = true;
            due = 0;
        }
    }
}

esp_err_t initialise() {
    std::unique_lock lock(mutex);
    ESP_RETURN_ON_ERROR(nvs_open("bridge_bt", NVS_READWRITE, &storage), tag, "NVS");
    size_t size = ESP_BD_ADDR_LEN;
    esp_err_t err = nvs_get_blob(storage, "target", selected.mac, &size);
    if (err == ESP_OK && size == ESP_BD_ADDR_LEN) set_address(selected);
    else if (err != ESP_ERR_NVS_NOT_FOUND) return ESP_ERR_INVALID_STATE;
    lock.unlock();

    // IDF's C macro uses {0} for the disabled BLE section of the S31 config.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    esp_bt_controller_config_t controller = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
#pragma GCC diagnostic pop
    ESP_RETURN_ON_ERROR(esp_bt_controller_init(&controller), tag, "controller");
    ESP_RETURN_ON_ERROR(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT), tag, "Classic");
    esp_bluedroid_config_t host = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_bluedroid_init_with_cfg(&host), tag, "Bluedroid");
    ESP_RETURN_ON_ERROR(esp_bluedroid_enable(), tag, "host");
    ESP_RETURN_ON_ERROR(esp_bt_gap_register_callback(gap_event), tag, "GAP");
    ESP_RETURN_ON_ERROR(esp_bt_gap_set_device_name(player::display_name), tag, "name");
    ESP_RETURN_ON_ERROR(esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE), tag, "scan mode");
    esp_bt_io_cap_t io = ESP_BT_IO_CAP_NONE;
    ESP_RETURN_ON_ERROR(esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &io, sizeof(io)), tag, "SSP");
    esp_bt_pin_code_t pin{};
    ESP_RETURN_ON_ERROR(esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 0, pin), tag, "PIN");
    ESP_RETURN_ON_ERROR(esp_a2d_register_callback(audio_event), tag, "A2DP");
    // Leave Bluedroid's internal SBC encoder at its default 44.1 kHz joint stereo.
    ESP_RETURN_ON_ERROR(esp_a2d_source_register_data_callback(
        [](uint8_t *out, int32_t bytes) -> int32_t { return player::read(out, bytes); }), tag, "PCM");
    return esp_a2d_source_init();
}

void apply_target_change(std::unique_lock<std::mutex> &lock) {
    auto peer = *pending_target;
    const bool removing = !peer.info.address[0];
    lock.unlock();
    // Avoid holding the status / callback mutex across flash operations.
    auto err = removing ? nvs_erase_key(storage, "target")
                        : nvs_set_blob(storage, "target", peer.mac, ESP_BD_ADDR_LEN);
    if (removing && err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(storage);
    lock.lock();
    pending_target.reset();
    storage_error = err != ESP_OK;
    if (storage_error) {
        ESP_LOGE(tag, "Could not save Bluetooth target: %s", esp_err_to_name(err));
        return;
    }
    if (removing) {
        state = State::Forgetting;
        due = now_ms() + 4000;
        peer = selected;
        player::set_ready(false);
        lock.unlock();
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_a2d_source_disconnect(peer.mac));
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_bt_gap_remove_bond_device(peer.mac));
    } else {
        selected = peer;
        count = 0;
        if (state == State::Scanning) {
            lock.unlock();
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_bt_gap_cancel_discovery());
        } else {
            state = State::Retrying;
            due = 0;
        }
    }
}
}  // namespace

void begin() {
    if (initialise() != ESP_OK) {
        std::lock_guard lock(mutex);
        state = State::Failed;
    } else {
        std::lock_guard lock(mutex);
        if (state == State::Starting) due = now_ms() + 10000;
    }
}

void set_enabled(bool on) {
    std::lock_guard lock(mutex);
    if (enabled == on) return;
    enabled = on;
    if (!on && (state == State::Streaming || state == State::Connected || state == State::Connecting)) {
        player::set_ready(false);
        state = State::Disconnecting;
        due = 0;
    } else if (state == State::Retrying) {
        due = 0;
    }
}

void loop() {
    const auto now = now_ms();
    std::unique_lock lock(mutex);
    if (pending_target) {
        apply_target_change(lock);
        return;
    }
    if (now < due) return;
    // Bluedroid posts commands to its own task. Never wait for queue space
    // with the callback mutex held. The PCM callback doesn't take this lock.
    if (state == State::Retrying || state == State::Connecting) {
        if (!enabled) return;
        auto peer = selected;
        state = State::Connecting;
        due = now + 25000;
        lock.unlock();
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_a2d_source_connect(peer.mac));
    } else if (state == State::Disconnecting) {
        // A cancelled connection may never deliver a disconnect event.
        if (due) {
            state = State::Retrying;
            due = 0;
            return;
        }
        auto peer = selected;
        due = now + 4000;
        lock.unlock();
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_a2d_source_disconnect(peer.mac));
    } else if (state == State::Connected) {
        auto cmd = media_ready ? ESP_A2D_MEDIA_CTRL_START : ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY;
        media_ready = false;
        due = now + 2000;
        lock.unlock();
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_a2d_media_ctrl(cmd));
    } else if (state == State::Scanning) {
        state = selected.info.address[0] ? State::Retrying : State::Idle;
        lock.unlock();
        esp_bt_gap_cancel_discovery();
    } else if (state == State::Forgetting) {
        // There may have been no link key, e.g. an unsuccessful first pairing.
        selected = {};
        state = State::Idle;
    } else if (state == State::Starting) {
        state = State::Failed;
        ESP_LOGE(tag, "Timed out waiting for A2DP initialisation");
    }
}

bool scan() {
    std::unique_lock lock(mutex);
    if (pending_target || state != State::Idle) return false;
    storage_error = false;
    state = State::Scanning;
    count = 0;
    due = now_ms() + 30000;
    lock.unlock();
    if (esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 8, 0) == ESP_OK) return true;
    lock.lock();
    state = State::Idle;
    return false;
}

bool connect(const char *address) {
    std::lock_guard lock(mutex);
    if (!address || pending_target || selected.info.address[0] ||
        (state != State::Idle && state != State::Scanning)) return false;
    for (int i = 0; i < count; ++i) {
        if (strcmp(address, found[i].info.address) != 0) continue;
        pending_target = found[i];
        return true;
    }
    return false;
}

void forget() {
    std::lock_guard lock(mutex);
    if (pending_target || !selected.info.address[0] || state == State::Forgetting ||
        state == State::Starting || state == State::Failed) return;
    pending_target = Peer{};
}

const char *status() {
    std::lock_guard lock(mutex);
    if (pending_target) return pending_target->info.address[0] ? "Saving" : "Forgetting";
    if (storage_error) return "Storage error";
    switch (state) {
    case State::Starting: return "Starting";
    case State::Idle: return "Idle";
    case State::Scanning: return "Scanning";
    case State::Connecting: return enabled ? "Connecting" : "Disabled";
    case State::Retrying: return enabled ? "Retrying" : "Disabled";
    case State::Connected: return "Connected";
    case State::Streaming: return "Streaming";
    case State::Disconnecting: return "Disconnecting";
    case State::Forgetting: return "Forgetting";
    case State::Failed: return "Bluetooth unavailable";
    }
    return "Bluetooth unavailable";
}

int devices(Device *out, int capacity) {
    std::lock_guard lock(mutex);
    int n = std::clamp(capacity, 0, count);
    for (int i = 0; i < n; ++i) out[i] = found[i].info;
    return n;
}

Device target() {
    std::lock_guard lock(mutex);
    return selected.info;
}
}  // namespace bt
