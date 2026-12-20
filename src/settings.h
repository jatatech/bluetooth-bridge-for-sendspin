#pragma once
#include <ArduinoJson.h>
#include <string>
#include <cstring>

struct Settings {
    std::string ssid;
    std::string password;
    std::string host;
    uint16_t port = 8927;

    // Leave a saved password alone when editing other settings. Never return it to the browser.
    bool update(JsonObjectConst data) {
        auto text = [&](const char *key, size_t limit) {
            auto value = data[key].as<JsonString>();
            return value && value.size() <= limit && strlen(value.c_str()) == value.size();
        };
        if (!text("ssid", 32) || !text("password", 63) || !text("host", 128) ||
            !data["port"].is<uint16_t>()) return false;
        const char *network = data["ssid"];
        const char *pass = data["password"];
        const char *server = data["host"];
        if (!*network || !*server || strspn(server, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != strlen(server) ||
            data["port"] == 0) return false;
        if (!*pass && ssid == network) pass = password.c_str();
        if (strlen(pass) < 8) return false;
        ssid = network;
        password = pass;
        host = server;
        port = data["port"].as<uint16_t>();
        return true;
    }

    void describe(JsonObject data) const {
        data["ssid"] = ssid;
        data["host"] = host;
        data["port"] = port;
    }
};
