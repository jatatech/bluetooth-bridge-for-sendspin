#include "settings.h"
#include "update.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "esp_psram.h"
#include "mdns.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include <atomic>
#include "bluetooth.h"
#include "player.h"
#if BRIDGE_TOUCH
#include "board.h"
#include "driver/i2c_master.h"
#include "esp_heap_caps.h"
#include "speaker.h"
#include "ui.h"
#endif

namespace {
constexpr char tag[] = "bridge";
Settings settings; // Immutable after startup. Changes take effect on reboot.
nvs_handle_t storage;
char hostname[32];
esp_netif_t *station;
std::atomic<bool> online{false}, joined{false}, retry{false}, restarting{false};
bool setupAP;
int64_t nextAttempt;
int64_t setupAfter;

void loadSettings() {
    ESP_ERROR_CHECK(nvs_open("bridge", NVS_READWRITE, &storage));
    // Remove the obsolete setup credential without touching saved settings or pairings.
    auto erased = nvs_erase_key(storage, "access");
    if (erased == ESP_OK) erased = nvs_commit(storage);
    if (erased != ESP_OK && erased != ESP_ERR_NVS_NOT_FOUND)
        ESP_LOGW(tag, "Could not remove obsolete setup credential");

    char json[1024];
    size_t size = sizeof(json);
    auto result = nvs_get_str(storage, "settings", json, &size);
    if (result == ESP_ERR_NVS_NOT_FOUND) return;
    ESP_ERROR_CHECK(result);
    JsonDocument doc;
    if (deserializeJson(doc, json) || !settings.update(doc.as<JsonObjectConst>()))
        ESP_LOGW(tag, "Invalid settings, starting setup network");
}

bool saveSettings(const Settings &next) {
    // Web and touch can submit concurrently. A successful save owns the reboot.
    if (!updates::reserve_restart()) return false;
    JsonDocument doc;
    next.describe(doc.to<JsonObject>());
    doc["password"] = next.password;
    std::string json;
    serializeJson(doc, json);
    const bool saved = !doc.overflowed() && !json.empty() &&
           nvs_set_str(storage, "settings", json.c_str()) == ESP_OK && nvs_commit(storage) == ESP_OK;
    if (!saved) updates::cancel_restart();
    return saved;
}

void wifiEvent(void *, esp_event_base_t base, int32_t id, void *data) {
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto event = static_cast<ip_event_got_ip_t *>(data);
        ESP_LOGI(tag, "Open http://" IPSTR "/ or http://%s.local/", IP2STR(&event->ip_info.ip), hostname);
        joined = true;
        online = true;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        online = false;
        retry = true;
    }
}

void openSetup() {
    wifi_config_t ap{};
    strlcpy(reinterpret_cast<char *>(ap.ap.ssid), hostname, sizeof(ap.ap.ssid));
    ap.ap.max_connection = 2;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_stop());
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    retry = true;
    setupAP = true;
    ESP_LOGI(tag, "Join %s and open http://192.168.4.1/", hostname);
}

void startNetwork() {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    station = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(station && esp_netif_create_default_wifi_ap() ? ESP_OK : ESP_FAIL);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, mac));
    snprintf(hostname, sizeof(hostname), "bridge-%02x%02x%02x", mac[3], mac[4], mac[5]);
    ESP_ERROR_CHECK(esp_netif_set_hostname(station, hostname));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifiEvent, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifiEvent, nullptr));
    ESP_ERROR_CHECK(esp_wifi_start());
    if (settings.ssid.empty()) {
        openSetup();
    } else {
        wifi_config_t wifi{};
        memcpy(wifi.sta.ssid, settings.ssid.data(), settings.ssid.size());
        memcpy(wifi.sta.password, settings.password.data(), settings.password.size());
        wifi.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        wifi.sta.pmf_cfg.capable = true;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi));
        setupAfter = esp_timer_get_time() + 30LL * 1000000;
        retry = true;
    }
    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set(hostname));
}

void networkLoop() {
    if (settings.ssid.empty()) return;
    const auto now = esp_timer_get_time();
    // Only a failed initial connection opens recovery. Later outages just retry.
    const bool recovery = !joined && now >= setupAfter && now < setupAfter + 600LL * 1000000;
    if (recovery && !setupAP) {
        openSetup();
    } else if (!recovery && setupAP) {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        setupAP = false;
    }
    if (!online && now >= nextAttempt && retry.exchange(false)) {
        if (esp_wifi_connect() != ESP_OK) retry = true;
        nextAttempt = now + (setupAP ? 15000000 : 5000000);
    }
}

esp_err_t page(httpd_req_t *req) {
    extern const char html[] asm("_binary_index_html_start");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    return httpd_resp_sendstr(req, html);
}

esp_err_t status(httpd_req_t *req) {
    JsonDocument doc;
    settings.describe(doc.to<JsonObject>());
    doc["name"] = hostname;
    doc["model"] = player::display_name;
    doc["online"] = online.load();
    const auto update = updates::snapshot();
    auto firmware = doc["update"].to<JsonObject>();
    firmware["current"] = update.current;
    firmware["latest"] = update.latest;
    firmware["state"] = update.state;
    firmware["message"] = update.message;
    firmware["progress"] = update.progress;
    doc["player"] = player::status();
    doc["code"] = player::pairing_code();
    doc["bt"] = bt::status();
#if BRIDGE_TOUCH
    doc["outBt"] = player::bt_output();
    doc["outSpeaker"] = player::speaker_output();
    doc["speakerAvailable"] = speaker::is_available();
#endif
    auto target = bt::target();
    doc["target"] = target.address;
    doc["targetName"] = target.name;
    auto devices = doc["devices"].to<JsonArray>();
    bt::Device list[16];
    int n = bt::devices(list, 16);
    for (int i = 0; i < n; ++i) {
        auto dev = devices.add<JsonObject>();
        dev["name"] = list[i].name;
        dev["address"] = list[i].address;
    }
    std::string json;
    serializeJson(doc, json);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json.c_str(), json.size());
}

esp_err_t api(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (req->method == HTTP_GET) return status(req);
    // Accept JSON writes, so a form on an unrelated website cannot submit changes.
    constexpr char jsonType[] = "application/json";
    constexpr size_t length = sizeof(jsonType) - 1;
    char type[64];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strncasecmp(type, jsonType, length) || (type[length] && type[length] != ';')) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Expected application/json.");
        return ESP_FAIL;
    }
    if (!req->content_len || req->content_len > 1024 || restarting) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Request refused.");
        return ESP_FAIL;
    }
    char body[1024];
    size_t pos = 0;
    while (pos < req->content_len) {
        int got = httpd_req_recv(req, body + pos, req->content_len - pos);
        if (got <= 0) return ESP_FAIL;
        pos += got;
    }
    JsonDocument doc;
    if (deserializeJson(doc, body, pos))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request.");
    const char *action = doc["action"] | "";
    if (!strcmp(action, "save")) {
        Settings next = settings;
        if (!next.update(doc.as<JsonObjectConst>()))
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Check Wi-Fi credentials, host and port.");
        if (!saveSettings(next))
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not save settings.");
        esp_err_t result = httpd_resp_sendstr(req, "Saved");
        restarting = true;
        return result;
    } else if (!strcmp(action, "checkUpdate")) {
        if (!updates::check())
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Check Wi-Fi and try again.");
    } else if (!strcmp(action, "installUpdate")) {
        if (!updates::install(doc["version"] | ""))
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Check for updates again.");
    } else if (!strcmp(action, "scan")) {
        if (!bt::scan()) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bluetooth is busy. Try again.");
    } else if (!strcmp(action, "connect")) {
        if (!bt::connect(doc["address"] | ""))
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Device unavailable. Scan again.");
    } else if (!strcmp(action, "forget")) {
        bt::forget();
    } else if (!strcmp(action, "pair")) {
        player::pair();
#if BRIDGE_TOUCH
    } else if (!strcmp(action, "outputs")) {
        if (doc["bt"].is<bool>()) player::set_bt_output(doc["bt"].as<bool>());
        if (doc["speaker"].is<bool>()) player::set_speaker_output(doc["speaker"].as<bool>());
#endif
    } else {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown action.");
    }
    return httpd_resp_sendstr(req, "OK");
}

void startWeb() {
    httpd_handle_t server{};
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = BRIDGE_TOUCH ? 8192 : 12288;
    config.lru_purge_enable = true;
    config.max_open_sockets = 4;
    ESP_ERROR_CHECK(httpd_start(&server, &config));
    httpd_uri_t route{};
    route.uri = "/";
    route.method = HTTP_GET;
    route.handler = page;
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &route));
    route.uri = "/api";
    route.handler = api;
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &route));
    route.method = HTTP_POST;
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &route));
}
}  // namespace

extern "C" void app_main() {
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_LOGI(tag, "PSRAM: %u bytes", static_cast<unsigned>(esp_psram_get_size()));
    loadSettings();
    startNetwork();
#if BRIDGE_TOUCH
    i2c_master_bus_handle_t i2c_bus = nullptr;
    i2c_master_bus_config_t bus_cfg{};
    bus_cfg.i2c_port = board::i2c_port;
    bus_cfg.sda_io_num = board::i2c_sda;
    bus_cfg.scl_io_num = board::i2c_scl;
    bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_cfg.glitch_ignore_cnt = 7;
    bus_cfg.flags.enable_internal_pullup = true;
    ESP_ERROR_CHECK_WITHOUT_ABORT(i2c_new_master_bus(&bus_cfg, &i2c_bus));

    speaker::begin(i2c_bus);
#endif
    player::begin(settings.host.c_str(), settings.port);
#if BRIDGE_TOUCH
    bt::set_enabled(player::bt_output());
#endif
    bt::begin();
    updates::begin();
    startWeb();
#if BRIDGE_TOUCH
    ui::Callbacks ui_cb{};
    ui_cb.settings = &settings;
    ui_cb.online = []() { return online.load(); };
    ui_cb.hostname = []() -> const char * { return hostname; };
    ui_cb.save_settings = saveSettings;
    ui_cb.request_restart = []() { restarting = true; };
    ESP_LOGI(tag, "Internal heap before UI: %u B free (largest %u B)",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    ui::begin(i2c_bus, ui_cb);
    ESP_LOGI(tag, "Internal heap after UI:  %u B free (largest %u B)",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));

#endif
    while (!restarting) {
        networkLoop();
#if BRIDGE_TOUCH
        ui::service_save();
        bt::set_enabled(player::bt_output());
#endif
        bt::loop();
        player::loop(online);
        if (updates::poll(online)) restarting = true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    player::save_pending();
    vTaskDelay(pdMS_TO_TICKS(750));
    esp_restart();
}
