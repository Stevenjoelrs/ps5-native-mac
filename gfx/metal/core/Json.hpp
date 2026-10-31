// Small strict JSON reader (RFC 8259) for shaderc reflection and the variant manifest.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_JSON_HPP
#define ANYPS5_GFX_METAL_CORE_JSON_HPP

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace AgcDriver::Metal::Json {

struct Value {
    enum class Type : std::uint8_t { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    // Numbers that are plain non-negative integers keep their exact value (64-bit keys).
    bool isUnsigned = false;
    std::uint64_t unsignedValue = 0;
    std::string string;
    std::vector<Value> array;
    std::map<std::string, Value> object;

    bool IsNull() const { return type == Type::Null; }
    const Value& operator[](const std::string& key) const;   // throws if absent or not an object
    const Value* Find(const std::string& key) const;          // null if absent
    std::uint64_t AsU64() const;                               // throws unless an exact unsigned integer
    std::uint32_t AsU32() const;
    bool AsBool() const;
    const std::string& AsString() const;
    const std::vector<Value>& AsArray() const;
};

Value Parse(std::string_view text);

}

#endif
