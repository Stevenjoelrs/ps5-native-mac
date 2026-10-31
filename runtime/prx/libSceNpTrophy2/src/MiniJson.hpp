// Minimal JSON DOM for the trophy store (host side only): parses the trophy configuration inside the game's
// sce_sys/trophy2/trophyNN.ucp (tropconf.json, tropmeta_<locale>.json), the UDS stat rules (uds/udsNN.ucp)
// and the runtime's own unlock record, and serialises that record. Strict RFC 8259 grammar (no comments,
// no trailing commas); \u escapes become UTF-8 (surrogate pairs combined, lone surrogates rejected).
// Depth is bounded so a hostile file cannot exhaust the host stack.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rt::trophy::json {

class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    std::string text;                 // String value, or the number's literal text (exact integer parsing)
    std::vector<Value> items;         // Array
    std::vector<std::pair<std::string, Value>> members;  // Object, in file order (first key wins on lookup)

    bool IsNull() const { return type == Type::Null; }
    bool IsBool() const { return type == Type::Bool; }
    bool IsNumber() const { return type == Type::Number; }
    bool IsString() const { return type == Type::String; }
    bool IsArray() const { return type == Type::Array; }
    bool IsObject() const { return type == Type::Object; }

    // Object member, or nullptr.
    const Value* Find(std::string_view key) const;
    // Non-negative integer from a number without fraction/exponent, or from a decimal string.
    std::optional<std::uint64_t> AsUnsigned() const;
};

// Returns nullopt on any syntax error, trailing garbage, or nesting deeper than 64.
std::optional<Value> Parse(std::string_view text);

// JSON string literal (with quotes) for `s`; control characters and '"' / '\\' are escaped, other bytes
// (UTF-8) are copied as is.
std::string Quote(std::string_view s);

}  // namespace rt::trophy::json
