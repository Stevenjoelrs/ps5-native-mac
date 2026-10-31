// Minimal strict JSON reader for build-time tools (mac/imports.json): objects, arrays, strings (with \uXXXX escapes,
// surrogate pairs), numbers (kept as double and as their source text), true/false/null. Malformed input throws
// std::runtime_error with the byte offset. Not used at run time.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace ldr::json {

struct Value {
    enum Kind { Null, Bool, Number, String, Array, Object } kind = Null;
    bool b = false;
    double num = 0;
    std::string str;                         // String, or the number's text
    std::vector<Value> arr;
    std::vector<std::string> keys;   // Object: member names, source order
    std::vector<Value> vals;         // Object: member values (vector<pair<string, Value>> would need Value complete)

    struct Item { const std::string& first; const Value& second; };
    std::vector<Item> items() const;  // Object members as (name, value), source order
    const Value* get(const std::string& k) const;
    const Value& at(const std::string& k) const {
        if (const Value* v = get(k)) return *v;
        throw std::runtime_error("json: missing key '" + k + "'");
    }
    const std::string& s() const {
        if (kind != String) throw std::runtime_error("json: expected a string");
        return str;
    }
    int64_t i() const {
        if (kind != Number) throw std::runtime_error("json: expected a number");
        return int64_t(num);
    }
};

inline std::vector<Value::Item> Value::items() const {
    std::vector<Item> o;
    for (size_t i = 0; i < keys.size(); ++i) o.push_back({keys[i], vals[i]});
    return o;
}
inline const Value* Value::get(const std::string& k) const {
    for (size_t i = 0; i < keys.size(); ++i)
        if (keys[i] == k) return &vals[i];
    return nullptr;
}

class Parser {
public:
    explicit Parser(const std::string& t) : t_(t) {}
    Value parse() {
        Value v = value();
        ws();
        if (p_ != t_.size()) fail("trailing data");
        return v;
    }

private:
    [[noreturn]] void fail(const char* what) const { throw std::runtime_error(std::string("json: ") + what + " at byte " + std::to_string(p_)); }
    void ws() {
        while (p_ < t_.size() && (t_[p_] == ' ' || t_[p_] == '\n' || t_[p_] == '\r' || t_[p_] == '\t')) ++p_;
    }
    char peek() {
        ws();
        if (p_ >= t_.size()) fail("unexpected end");
        return t_[p_];
    }
    void expect(char c) {
        if (peek() != c) fail("unexpected character");
        ++p_;
    }
    bool lit(const char* w) {
        const std::string s(w);
        if (t_.compare(p_, s.size(), s) == 0) { p_ += s.size(); return true; }
        return false;
    }
    static void utf8(std::string& o, uint32_t c) {
        if (c < 0x80) o += char(c);
        else if (c < 0x800) { o += char(0xC0 | (c >> 6)); o += char(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { o += char(0xE0 | (c >> 12)); o += char(0x80 | ((c >> 6) & 0x3F)); o += char(0x80 | (c & 0x3F)); }
        else { o += char(0xF0 | (c >> 18)); o += char(0x80 | ((c >> 12) & 0x3F)); o += char(0x80 | ((c >> 6) & 0x3F)); o += char(0x80 | (c & 0x3F)); }
    }
    uint32_t hex4() {
        if (p_ + 4 > t_.size()) fail("short \\u escape");
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = t_[p_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= uint32_t(c - '0');
            else if (c >= 'a' && c <= 'f') v |= uint32_t(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= uint32_t(c - 'A' + 10);
            else fail("bad \\u escape");
        }
        return v;
    }
    std::string string() {
        expect('"');
        std::string o;
        while (true) {
            if (p_ >= t_.size()) fail("unterminated string");
            const char c = t_[p_++];
            if (c == '"') break;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') { o += c; continue; }
            if (p_ >= t_.size()) fail("unterminated escape");
            const char e = t_[p_++];
            switch (e) {
                case '"': o += '"'; break;
                case '\\': o += '\\'; break;
                case '/': o += '/'; break;
                case 'b': o += '\b'; break;
                case 'f': o += '\f'; break;
                case 'n': o += '\n'; break;
                case 'r': o += '\r'; break;
                case 't': o += '\t'; break;
                case 'u': {
                    uint32_t cp = hex4();
                    if (cp >= 0xD800 && cp < 0xDC00) {
                        if (!lit("\\u")) fail("lone high surrogate");
                        const uint32_t lo = hex4();
                        if (lo < 0xDC00 || lo >= 0xE000) fail("bad low surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp < 0xE000) {
                        fail("lone low surrogate");
                    }
                    utf8(o, cp);
                    break;
                }
                default: fail("bad escape");
            }
        }
        return o;
    }
    Value value() {
        Value v;
        const char c = peek();
        if (c == '{') {
            ++p_;
            v.kind = Value::Object;
            if (peek() == '}') { ++p_; return v; }
            while (true) {
                v.keys.push_back(string());
                expect(':');
                v.vals.push_back(value());
                if (peek() == ',') { ++p_; continue; }
                expect('}');
                return v;
            }
        }
        if (c == '[') {
            ++p_;
            v.kind = Value::Array;
            if (peek() == ']') { ++p_; return v; }
            while (true) {
                v.arr.push_back(value());
                if (peek() == ',') { ++p_; continue; }
                expect(']');
                return v;
            }
        }
        if (c == '"') { v.kind = Value::String; v.str = string(); return v; }
        if (lit("true")) { v.kind = Value::Bool; v.b = true; return v; }
        if (lit("false")) { v.kind = Value::Bool; return v; }
        if (lit("null")) return v;
        const size_t s = p_;
        if (p_ < t_.size() && t_[p_] == '-') ++p_;
        while (p_ < t_.size() && ((t_[p_] >= '0' && t_[p_] <= '9') || t_[p_] == '.' || t_[p_] == 'e' || t_[p_] == 'E' || t_[p_] == '+' || t_[p_] == '-')) ++p_;
        if (s == p_) fail("unexpected character");
        v.kind = Value::Number;
        v.str = t_.substr(s, p_ - s);
        size_t used = 0;
        try { v.num = std::stod(v.str, &used); } catch (...) { fail("bad number"); }
        if (used != v.str.size()) fail("bad number");
        return v;
    }
    const std::string& t_;
    size_t p_ = 0;
};

inline Value parse(const std::string& text) { return Parser(text).parse(); }

}  // namespace ldr::json
