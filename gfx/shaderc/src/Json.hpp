// Minimal JSON writer for reflection output (stable key order = insertion order).
#ifndef ANYPS5_GFX_SHADERC_JSON_HPP
#define ANYPS5_GFX_SHADERC_JSON_HPP

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace shaderc::json {

inline std::string Quote(const std::string& text) {
    std::string out = "\"";
    for (const unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                    out += buffer;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
    return out;
}

class Writer {
public:
    Writer& BeginObject() { Separator(); out += "{"; first.push_back(true); return *this; }
    Writer& EndObject() { first.pop_back(); out += "}"; return *this; }
    Writer& BeginArray() { Separator(); out += "["; first.push_back(true); return *this; }
    Writer& EndArray() { first.pop_back(); out += "]"; return *this; }
    Writer& Key(const std::string& key) { Separator(); out += Quote(key) + ":"; pendingKey = true; return *this; }
    Writer& String(const std::string& value) { Separator(); out += Quote(value); return *this; }
    Writer& Uint(std::uint64_t value) { Separator(); out += std::to_string(value); return *this; }
    Writer& Bool(bool value) { Separator(); out += value ? "true" : "false"; return *this; }
    Writer& Null() { Separator(); out += "null"; return *this; }
    const std::string& Text() const { return out; }

private:
    void Separator() {
        if (pendingKey) { pendingKey = false; return; }
        if (!first.empty()) {
            if (!first.back()) out += ",";
            first.back() = false;
        }
    }
    std::string out;
    std::vector<bool> first;
    bool pendingKey = false;
};

}

#endif
