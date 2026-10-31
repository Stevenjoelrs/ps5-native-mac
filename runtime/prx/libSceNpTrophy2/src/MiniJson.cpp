#include "prx/libSceNpTrophy2/src/MiniJson.hpp"

#include <charconv>
#include <cstdio>

namespace rt::trophy::json {
namespace {

constexpr int kMaxDepth = 64;

struct Parser {
    std::string_view s;
    std::size_t pos = 0;

    void SkipWs() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) ++pos;
    }

    bool Literal(std::string_view word) {
        if (s.substr(pos, word.size()) != word) return false;
        pos += word.size();
        return true;
    }

    static void AppendUtf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool Hex4(std::uint32_t* out) {
        if (pos + 4 > s.size()) return false;
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s[pos++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return false;
        }
        *out = v;
        return true;
    }

    bool String(std::string* out) {
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        while (pos < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[pos++]);
            if (c == '"') return true;
            if (c < 0x20) return false;
            if (c != '\\') {
                *out += static_cast<char>(c);
                continue;
            }
            if (pos >= s.size()) return false;
            const char e = s[pos++];
            switch (e) {
            case '"': *out += '"'; break;
            case '\\': *out += '\\'; break;
            case '/': *out += '/'; break;
            case 'b': *out += '\b'; break;
            case 'f': *out += '\f'; break;
            case 'n': *out += '\n'; break;
            case 'r': *out += '\r'; break;
            case 't': *out += '\t'; break;
            case 'u': {
                std::uint32_t cp = 0;
                if (!Hex4(&cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00) {
                    std::uint32_t lo = 0;
                    if (!Literal("\\u") || !Hex4(&lo) || lo < 0xDC00 || lo >= 0xE000) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp < 0xE000) {
                    return false;
                }
                AppendUtf8(*out, cp);
                break;
            }
            default: return false;
            }
        }
        return false;
    }

    bool Number(std::string* out) {
        const std::size_t start = pos;
        if (pos < s.size() && s[pos] == '-') ++pos;
        if (pos >= s.size()) return false;
        if (s[pos] == '0') {
            ++pos;
        } else if (s[pos] >= '1' && s[pos] <= '9') {
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        } else {
            return false;
        }
        if (pos < s.size() && s[pos] == '.') {
            ++pos;
            const std::size_t digits = pos;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            if (pos == digits) return false;
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            ++pos;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
            const std::size_t digits = pos;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            if (pos == digits) return false;
        }
        out->assign(s.substr(start, pos - start));
        return true;
    }

    bool Parse(Value* v, int depth) {
        if (depth > kMaxDepth) return false;
        SkipWs();
        if (pos >= s.size()) return false;
        const char c = s[pos];
        if (c == '{') {
            ++pos;
            v->type = Value::Type::Object;
            SkipWs();
            if (pos < s.size() && s[pos] == '}') { ++pos; return true; }
            for (;;) {
                SkipWs();
                std::string key;
                if (!String(&key)) return false;
                SkipWs();
                if (pos >= s.size() || s[pos] != ':') return false;
                ++pos;
                Value member;
                if (!Parse(&member, depth + 1)) return false;
                v->members.emplace_back(std::move(key), std::move(member));
                SkipWs();
                if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                if (pos < s.size() && s[pos] == '}') { ++pos; return true; }
                return false;
            }
        }
        if (c == '[') {
            ++pos;
            v->type = Value::Type::Array;
            SkipWs();
            if (pos < s.size() && s[pos] == ']') { ++pos; return true; }
            for (;;) {
                Value item;
                if (!Parse(&item, depth + 1)) return false;
                v->items.push_back(std::move(item));
                SkipWs();
                if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                if (pos < s.size() && s[pos] == ']') { ++pos; return true; }
                return false;
            }
        }
        if (c == '"') {
            v->type = Value::Type::String;
            return String(&v->text);
        }
        if (Literal("true")) { v->type = Value::Type::Bool; v->boolean = true; return true; }
        if (Literal("false")) { v->type = Value::Type::Bool; v->boolean = false; return true; }
        if (Literal("null")) { v->type = Value::Type::Null; return true; }
        v->type = Value::Type::Number;
        return Number(&v->text);
    }
};

}  // namespace

const Value* Value::Find(std::string_view key) const {
    if (type != Type::Object) return nullptr;
    for (const auto& [k, v] : members) {
        if (k == key) return &v;
    }
    return nullptr;
}

std::optional<std::uint64_t> Value::AsUnsigned() const {
    if (type != Type::Number && type != Type::String) return std::nullopt;
    std::uint64_t value = 0;
    const char* first = text.data();
    const char* last = text.data() + text.size();
    const auto [end, error] = std::from_chars(first, last, value);
    if (error != std::errc{} || end != last || first == last) return std::nullopt;
    return value;
}

std::optional<Value> Parse(std::string_view text) {
    // A UTF-8 byte order mark is tolerated (tool-generated configuration files carry one).
    if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    Parser p{text};
    Value v;
    if (!p.Parse(&v, 0)) return std::nullopt;
    p.SkipWs();
    if (p.pos != text.size()) return std::nullopt;
    return v;
}

std::string Quote(std::string_view s) {
    std::string out = "\"";
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        } else {
            out += ch;
        }
    }
    out += '"';
    return out;
}

}  // namespace rt::trophy::json
