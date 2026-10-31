// SPDX-License-Identifier: GPL-2.0-only
#include "Json.hpp"
#include "Common.hpp"
#include <cmath>
#include <cstdlib>

namespace AgcDriver::Metal::Json {

namespace {

class Parser {
public:
    explicit Parser(std::string_view text) : s(text) {}
    Value Document() {
        auto v = parseValue(0);
        skipSpace();
        if (pos != s.size()) fail("trailing characters");
        return v;
    }

private:
    [[noreturn]] void fail(const std::string& what) const { throw MetalBackendError("JSON: " + what + " at byte " + std::to_string(pos)); }
    void skipSpace() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) ++pos;
    }
    bool consume(char c) {
        skipSpace();
        if (pos < s.size() && s[pos] == c) {
            ++pos;
            return true;
        }
        return false;
    }
    void expect(char c) {
        if (!consume(c)) fail(std::string("expected '") + c + "'");
    }
    void literal(std::string_view word) {
        if (s.substr(pos, word.size()) != word) fail("invalid literal");
        pos += word.size();
    }
    Value parseValue(int depth) {
        if (depth > 64) fail("nesting too deep");
        skipSpace();
        if (pos >= s.size()) fail("unexpected end");
        Value v;
        const char c = s[pos];
        if (c == '{') {
            ++pos;
            v.type = Value::Type::Object;
            if (consume('}')) return v;
            do {
                skipSpace();
                if (pos >= s.size() || s[pos] != '"') fail("expected a key");
                auto key = parseString();
                expect(':');
                if (v.object.count(key)) fail("duplicate key '" + key + "'");
                v.object.emplace(std::move(key), parseValue(depth + 1));
            } while (consume(','));
            expect('}');
        } else if (c == '[') {
            ++pos;
            v.type = Value::Type::Array;
            if (consume(']')) return v;
            do v.array.push_back(parseValue(depth + 1));
            while (consume(','));
            expect(']');
        } else if (c == '"') {
            v.type = Value::Type::String;
            v.string = parseString();
        } else if (c == 't') {
            literal("true");
            v.type = Value::Type::Bool;
            v.boolean = true;
        } else if (c == 'f') {
            literal("false");
            v.type = Value::Type::Bool;
        } else if (c == 'n') {
            literal("null");
        } else {
            parseNumber(v);
        }
        return v;
    }
    void parseNumber(Value& v) {
        const auto begin = pos;
        if (pos < s.size() && s[pos] == '-') ++pos;
        if (pos >= s.size() || !(s[pos] >= '0' && s[pos] <= '9')) fail("invalid number");
        if (s[pos] == '0') ++pos;
        else
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        bool integral = true;
        if (pos < s.size() && s[pos] == '.') {
            integral = false;
            ++pos;
            if (pos >= s.size() || !(s[pos] >= '0' && s[pos] <= '9')) fail("invalid fraction");
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            integral = false;
            ++pos;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
            if (pos >= s.size() || !(s[pos] >= '0' && s[pos] <= '9')) fail("invalid exponent");
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        }
        const std::string text(s.substr(begin, pos - begin));
        v.type = Value::Type::Number;
        v.number = std::strtod(text.c_str(), nullptr);
        if (integral && text[0] != '-') {
            std::uint64_t value = 0;
            bool overflow = false;
            for (const char d : text) {
                const std::uint64_t digit = static_cast<std::uint64_t>(d - '0');
                if (value > (UINT64_MAX - digit) / 10) overflow = true;
                value = value * 10 + digit;
            }
            if (!overflow) {
                v.isUnsigned = true;
                v.unsignedValue = value;
            }
        }
    }
    static void appendUtf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) {
            out += static_cast<char>(0xc0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3f));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xe0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
            out += static_cast<char>(0x80 | (cp & 0x3f));
        } else {
            out += static_cast<char>(0xf0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
            out += static_cast<char>(0x80 | (cp & 0x3f));
        }
    }
    std::uint32_t hex4() {
        if (pos + 4 > s.size()) fail("short \\u escape");
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s[pos++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint32_t>(c - 'A' + 10);
            else fail("invalid \\u escape");
        }
        return v;
    }
    std::string parseString() {
        ++pos;  // opening quote
        std::string out;
        while (true) {
            if (pos >= s.size()) fail("unterminated string");
            const char c = s[pos++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos >= s.size()) fail("unterminated escape");
            const char e = s[pos++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    auto cp = hex4();
                    if (cp >= 0xd800 && cp < 0xdc00) {
                        if (s.substr(pos, 2) != "\\u") fail("lone high surrogate");
                        pos += 2;
                        const auto low = hex4();
                        if (low < 0xdc00 || low >= 0xe000) fail("invalid low surrogate");
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                    } else if (cp >= 0xdc00 && cp < 0xe000) {
                        fail("lone low surrogate");
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: fail("invalid escape");
            }
        }
    }
    std::string_view s;
    std::size_t pos = 0;
};

}

Value Parse(std::string_view text) { return Parser(text).Document(); }

const Value& Value::operator[](const std::string& key) const {
    const auto* v = Find(key);
    if (v == nullptr) throw MetalBackendError("JSON: missing key '" + key + "'");
    return *v;
}
const Value* Value::Find(const std::string& key) const {
    if (type != Type::Object) throw MetalBackendError("JSON: '" + key + "' looked up in a non-object");
    const auto found = object.find(key);
    return found != object.end() ? &found->second : nullptr;
}
std::uint64_t Value::AsU64() const {
    if (type != Type::Number || !isUnsigned) throw MetalBackendError("JSON: expected an unsigned integer");
    return unsignedValue;
}
std::uint32_t Value::AsU32() const {
    const auto v = AsU64();
    if (v > UINT32_MAX) throw MetalBackendError("JSON: integer does not fit 32 bits");
    return static_cast<std::uint32_t>(v);
}
bool Value::AsBool() const {
    if (type != Type::Bool) throw MetalBackendError("JSON: expected a boolean");
    return boolean;
}
const std::string& Value::AsString() const {
    if (type != Type::String) throw MetalBackendError("JSON: expected a string");
    return string;
}
const std::vector<Value>& Value::AsArray() const {
    if (type != Type::Array) throw MetalBackendError("JSON: expected an array");
    return array;
}

}
