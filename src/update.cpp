#include "update.h"
#include "release.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_netif_sntp.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "psa/crypto.h"
#include <algorithm>
#include <ctime>
#include <mutex>

#if !CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE || !CONFIG_MBEDTLS_HAVE_TIME_DATE
#error Regenerate sdkconfig for this board using sdkconfig.defaults before building.
#endif

#if BRIDGE_TOUCH
#define BOARD_ID "touch"
#else
#define BOARD_ID "s31"
#endif
#define RELEASE_URL "https://jatatech.github.io/bluetooth-bridge-for-sendspin/" BOARD_ID "/"

namespace updates {
namespace {
constexpr int64_t second = 1000000;
constexpr int64_t hour = 3600 * second;
std::mutex lock;
Snapshot status{{}, {}, "No checks yet.", -1, "idle", false};
Release offered{};
int64_t nextCheck, confirmAt;
bool saving, running, installing, restart, report;

void show(const char *state, const char *message) {
    status.state = state;
    strlcpy(status.message, message, sizeof(status.message));
    status.progress = -1;
}

struct Https {
    esp_http_client_handle_t client = nullptr;
    ~Https() {
        if (client) esp_http_client_cleanup(client);
    }

    bool open(const char *url, bool post = false) {
        esp_http_client_config_t config{};
        config.url = url;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.timeout_ms = post ? 5000 : 15000;
        config.disable_auto_redirect = true;
        config.method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET;
        client = esp_http_client_init(&config);
        return client && esp_http_client_open(client, 0) == ESP_OK &&
               esp_http_client_fetch_headers(client) >= 0 &&
               esp_http_client_get_status_code(client) == (post ? 204 : 200);
    }
};

const char *fetchRelease(Release &release) {
    const auto *slot = esp_ota_get_next_update_partition(nullptr);
    if (!slot) return "Install over USB to enable Wi-Fi updates.";
    Https request;
    if (!request.open(RELEASE_URL "update.json")) return "Could not reach GitHub. Try again later.";
    char json[512];
    const int length = esp_http_client_read_response(request.client, json, sizeof(json));
    if (length <= 0 || length == sizeof(json) || !esp_http_client_is_complete_data_received(request.client) ||
        !parse_release(json, length, BOARD_ID, slot->size, release))
        return "Invalid release details. Check again later.";
    return nullptr;
}

struct Download {
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    esp_ota_handle_t writer = 0;
    ~Download() {
        if (writer) esp_ota_abort(writer);
        psa_hash_abort(&hash);
    }
};

const char *download(const Release &release) {
    const auto *slot = esp_ota_get_next_update_partition(nullptr);
    Https request;
    if (!slot || !request.open(RELEASE_URL "firmware.bin"))
        return "Could not download firmware. Check again.";
    const auto length = esp_http_client_get_content_length(request.client);
    if (length > 0 && length != release.size) return "Release changed. Check again.";

    Download image;
    if (psa_crypto_init() != PSA_SUCCESS || psa_hash_setup(&image.hash, PSA_ALG_SHA_256) != PSA_SUCCESS ||
        esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &image.writer) != ESP_OK)
        return "Could not start the update. Try again.";

    char buffer[4096];
    uint32_t received = 0;
    while (received < release.size) {
        int n = esp_http_client_read(request.client, buffer, std::min<size_t>(sizeof(buffer), release.size - received));
        if (n <= 0) return "Download interrupted. Check again.";
        if (psa_hash_update(&image.hash, reinterpret_cast<uint8_t *>(buffer), n) != PSA_SUCCESS ||
            esp_ota_write(image.writer, buffer, n) != ESP_OK)
            return "Could not write firmware. Check again.";
        received += n;
        std::lock_guard guard(lock);
        status.progress = received * 100 / release.size;
    }

    uint8_t digest[32];
    size_t size;
    if ((esp_http_client_is_chunked_response(request.client) &&
         esp_http_client_read(request.client, buffer, 1) > 0) ||
        !esp_http_client_is_complete_data_received(request.client) ||
        psa_hash_finish(&image.hash, digest, sizeof(digest), &size) != PSA_SUCCESS ||
        size != sizeof(digest) || memcmp(digest, release.digest, size))
        return "Firmware checksum failed. Check again.";

    const auto result = esp_ota_end(image.writer);
    image.writer = 0; // esp_ota_end releases the handle even on failure.
    esp_app_desc_t desc{};
    if (result != ESP_OK || esp_ota_get_partition_description(slot, &desc) != ESP_OK ||
        strncmp(desc.project_name, esp_app_get_description()->project_name, sizeof(desc.project_name)) ||
        strncmp(desc.version, release.version, sizeof(desc.version)))
        return "Wrong board or firmware version. Check again.";
    if (esp_ota_set_boot_partition(slot) != ESP_OK) return "Could not switch firmware. Check again.";
    return nullptr;
}

// One short-lived task owns HTTPS and flash writes. The UI only takes the lock
// to request work or copy the current status.
void run() {
    bool install, count;
    Release release;
    {
        std::lock_guard guard(lock);
        install = installing;
        count = report;
        release = offered;
    }
    if (time(nullptr) < 1704067200 && esp_netif_sntp_sync_wait(pdMS_TO_TICKS(15000)) != ESP_OK) {
        std::lock_guard guard(lock);
        show("error", "Clock not set. Check internet access and try again.");
        nextCheck = esp_timer_get_time() + hour;
        running = installing = false;
        return;
    }
#ifdef INSTALL_COUNTER_HOST
    if (count) {
        Https request;
        request.open("https://" INSTALL_COUNTER_HOST "/ota/" BOARD_ID, true);
    }
#else
    (void)count;
#endif
    auto error = install ? download(release) : fetchRelease(release);
    std::lock_guard guard(lock);
    report = running = installing = false;
    nextCheck = esp_timer_get_time() + (error ? hour : 24 * hour);
    if (error) {
        show("error", error);
    } else if (install) {
        show("restarting", "Restarting...");
        restart = true;
    } else if (release_number(release.version) > release_number(status.current)) {
        offered = release;
        strlcpy(status.latest, release.version, sizeof(status.latest));
        show("available", "Update available.");
    } else {
        show("current", "Firmware is up to date.");
    }
}

bool start(bool install) {
    if (running || saving || restart || confirmAt || !status.online) return false;
    running = true;
    installing = install;
    if (install) {
        show("installing", "Installing update. Keep the bridge powered on.");
    } else {
        status.latest[0] = 0;
        show("checking", "Checking for updates...");
    }
    if (xTaskCreate([](void *) { run(); vTaskDelete(nullptr); }, "update", 16384,
                    nullptr, 2, nullptr) == pdPASS) return true;
    running = installing = false;
    nextCheck = esp_timer_get_time() + hour;
    show("error", "Low memory. Restart the bridge and try again.");
    return false;
}
}

void begin() {
    strlcpy(status.current, esp_app_get_description()->version, sizeof(status.current));
    esp_ota_img_states_t state;
    nextCheck = esp_timer_get_time() + 20 * second;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        confirmAt = nextCheck;
        show("checking", "Checking startup...");
    }
}

bool poll(bool online) {
    std::lock_guard guard(lock);
    const int64_t now = esp_timer_get_time();
    static bool clockStarted = false;
    if (online && !clockStarted) {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("time.cloudflare.com");
        clockStarted = esp_netif_sntp_init(&config) == ESP_OK;
    }
    status.online = online && clockStarted;
    // A working local bridge must be able to confirm a boot even without internet.
    if (confirmAt && now >= confirmAt) {
        if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) {
            esp_ota_mark_app_invalid_rollback_and_reboot();
            return true;
        }
        confirmAt = 0;
        report = true;
        show("idle", "Update installed.");
    }
    if (status.online && !running && now >= nextCheck) start(false);
    return restart;
}

Snapshot snapshot() {
    std::lock_guard guard(lock);
    return status;
}

bool check() {
    std::lock_guard guard(lock);
    return start(false);
}

bool install(const char *version) {
    std::lock_guard guard(lock);
    return version && !strcmp(status.state, "available") && !strcmp(version, status.latest) && start(true);
}

bool reserve_restart() {
    std::lock_guard guard(lock);
    if (saving || restart || installing || confirmAt) return false;
    saving = true;
    return true;
}

void cancel_restart() {
    std::lock_guard guard(lock);
    saving = false;
}
}
