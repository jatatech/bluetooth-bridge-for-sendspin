#include "release.h"
#include <cassert>
#include <string>

int main() {
    using namespace updates;
    assert(release_number("v1.10.0") > release_number("v1.9.99"));
    assert(release_number("v2.0.0") > release_number("v1.99.99"));
    assert(release_number("v1.0.1") > release_number("v1.0.0"));
    for (auto version : {"local", "1.0.0", "v01.2.3", "v1.0", "v.0.2", "v1.2.3-rc1",
                         "v1.2.3.4", "v1.0.1000000", "v1.-1.2", "v1..0"})
        assert(!release_number(version));

    constexpr uint32_t capacity = 6 * 1024 * 1024;
    Release release{};
    JsonDocument doc;
    doc["size"] = capacity;
    doc["board"] = "touch";
    doc["version"] = "v1.0.0";
    doc["sha256"] = std::string(62, '0') + "af";
    auto parse = [&](const char *board) {
        std::string json;
        serializeJson(doc, json);
        return parse_release(json.data(), json.size(), board, capacity, release);
    };
    assert(parse("touch"));
    assert(release.size == capacity && !strcmp(release.version, "v1.0.0"));
    assert(release.digest[0] == 0 && release.digest[31] == 0xaf);
    assert(!parse("s31"));
    doc["board"] = "s31";
    assert(parse("s31"));
    for (int size : {-1, 0, 287, int(capacity) + 1}) {
        doc["size"] = size;
        assert(!parse("s31"));
    }
    doc["size"] = capacity;
    doc["sha256"] = std::string(64, 'x');
    assert(!parse("s31"));
    doc["sha256"] = "aabb";
    assert(!parse("s31"));
    doc["sha256"] = std::string(64, '1');
    doc["version"] = std::string("v1.0.0\0x", 8);
    assert(!parse("s31"));
    doc.remove("version");
    assert(!parse("s31"));
    assert(!parse_release("{", 1, "s31", capacity, release));
}
