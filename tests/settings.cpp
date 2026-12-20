// Host test using the same ArduinoJson dependency that PlatformIO resolved.
#include "settings.h"
#include <cassert>

int main() {
    Settings settings;
    JsonDocument doc;
    auto data = doc.to<JsonObject>();
    data["ssid"] = "studio";
    data["host"] = "192.168.1.50";
    data["port"] = 8927;
    data["password"] = "";
    assert(!settings.update(data));
    data["password"] = "a-test-password";
    assert(settings.update(data));
    assert(settings.password == "a-test-password");
    JsonDocument visible;
    settings.describe(visible.to<JsonObject>());
    assert(visible["password"].isNull());
    data["password"] = "";
    data["host"] = "music.local";
    assert(settings.update(data));
    assert(settings.password == "a-test-password");
    data["ssid"] = "other";
    assert(!settings.update(data));
    data["password"] = "new network password";
    data["port"] = 65536;
    assert(!settings.update(data));
    data["port"] = 0;
    assert(!settings.update(data));
    data["port"] = 8927;
    data["host"] = "ws://music:8927/sendspin";
    assert(!settings.update(data));
    data["host"] = "music.local";
    assert(settings.ssid == "studio");
    data["ssid"] = std::string(33, 'a');
    assert(!settings.update(data));
    data["ssid"] = std::string(32, 'a');
    assert(settings.update(data));
}
