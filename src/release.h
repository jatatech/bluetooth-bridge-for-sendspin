#pragma once
#include <ArduinoJson.h>
#include <cstdint>
#include <cstring>

namespace updates {
struct Release {
    char version[32];
    uint32_t size;
    uint8_t digest[32];
};

// Stable tags use three numeric fields. Reserve zero for local or malformed builds.
inline uint64_t release_number(const char *version) {
    if (*version++ != 'v') return 0;
    uint64_t result = 0;
    for (int field = 0; field < 3; ++field) {
        const char *start = version;
        unsigned value = 0;
        while (*version >= '0' && *version <= '9') {
            if (version - start == 6) return 0;
            value = value * 10 + (*version++ - '0');
        }
        if (start == version || (version - start > 1 && *start == '0')) return 0;
        if (*version++ != (field == 2 ? '\0' : '.')) return 0;
        result = result * 1000000 + value;
    }
    return result + 1;
}

inline bool parse_release(const char *json, size_t length, const char *board,
                          uint32_t capacity, Release &out) {
    JsonDocument doc;
    if (deserializeJson(doc, json, length)) return false;
    const auto version = doc["version"].as<JsonString>();
    const auto hash = doc["sha256"].as<JsonString>();
    const auto target = doc["board"].as<JsonString>();
    if (!version || version.size() >= sizeof(out.version) ||
        version.size() != strlen(version.c_str()) || !release_number(version.c_str()) ||
        !target || target.size() != strlen(board) || strcmp(target.c_str(), board) ||
        !hash || hash.size() != 64 || !doc["size"].is<uint32_t>()) return false;
    out.size = doc["size"].as<uint32_t>();
    if (out.size < 288 || out.size > capacity) return false;
    strcpy(out.version, version.c_str());
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(out.digest); ++i) {
        auto high = static_cast<const char *>(memchr(digits, hash.c_str()[2*i], 16));
        auto low = static_cast<const char *>(memchr(digits, hash.c_str()[2*i+1], 16));
        if (!high || !low) return false;
        out.digest[i] = (high - digits) * 16 + (low - digits);
    }
    return true;
}
}
