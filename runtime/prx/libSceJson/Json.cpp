// libSceJson2 (module libSceJson): sce::Json, a real JSON parser, document tree and serializer.
//
// References: Kyty src/libs/libJson2.cpp (object layouts: Value is 32 bytes with the type at +28, String/Array/
// Object are one pointer; NIDs), AnyPS5 core/libs/prx/libSceJson2/Export.cpp (API surface, numeric typing),
// PS4 error table (psdevwiki "Error Codes"): SCE_JSON_ERROR_PARSE_INVALID_CHAR 0x80848101, NOMEM 0x80848102,
// NOINIT 0x80848110, MULTIPLEINIT 0x80848111, SPECIAL_FLOAT 0x80848114, INVALID_ARGUMENT 0x80848120.
//
// The guest owns the storage of every sce::Json object (stack or heap, sized by the SDK headers), so the
// constructors write exactly the documented layout and keep the payload (string text, array elements, object
// members) in host-heap blocks the object points at. Guest pointers are host pointers (ABI_BRIDGE §2), so the
// pointers this library hands back (c_str(), getString(), operator[]) are directly usable by guest code.
//
// Semantics:
//  * Initializer::initialize / terminate keep the library state; a second initialize is MULTIPLEINIT, terminate
//    without initialize and Parser::parse before initialize are NOINIT (parsing needs the allocator the
//    initializer installs).
//  * Parser::parse(value, text, size) parses RFC 8259 JSON from text[0..size); a NUL byte ends the input. One
//    value, optional surrounding whitespace, nothing else. Integers that fit int64 are Integer, larger positive
//    ones that fit uint64 are UInteger, everything else (fraction/exponent/overflow) is Real; a number that
//    overflows a double is SPECIAL_FLOAT. \uXXXX escapes (with surrogate pairs) become UTF-8. On error the
//    destination value is left unchanged. Duplicate object keys: the last one wins, at the first one's position.
//  * Objects keep member insertion order (parse order); serialize writes compact JSON in that order; strings are
//    escaped (", \, control characters; '/' and non-ASCII bytes are written as is); reals use the shortest
//    representation that round-trips (%.17g trimmed); NaN/Inf cannot be serialized (SPECIAL_FLOAT).
//  * Typed getters on a value of another type return a static default value of the requested type (false, 0,
//    0.0, "", [], {}); Integer/UInteger/Real convert where the value is representable. operator[](key) and
//    operator[](index) on a missing member return a static null value.
//
// Known divergence (item P-JSON-ALLOC): allocations come from the host heap, not from the guest MemAllocator
// installed with InitParameter2::setAllocator (calling a guest virtual from a library needs rt::GuestFn,
// ABI_BRIDGE §5, which does not exist yet). The allocator and its user data are recorded.
#include "prx/libc/include/General.hpp"

#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int SCE_JSON_ERROR_PARSE_INVALID_CHAR = static_cast<int>(0x80848101);
constexpr int SCE_JSON_ERROR_NOMEM = static_cast<int>(0x80848102);
constexpr int SCE_JSON_ERROR_NOINIT = static_cast<int>(0x80848110);
constexpr int SCE_JSON_ERROR_MULTIPLEINIT = static_cast<int>(0x80848111);
constexpr int SCE_JSON_ERROR_SPECIAL_FLOAT = static_cast<int>(0x80848114);
constexpr int SCE_JSON_ERROR_INVALID_ARGUMENT = static_cast<int>(0x80848120);

enum ValueType : std::uint32_t {
    kNull = 0,
    kBoolean = 1,
    kInteger = 2,
    kUInteger = 3,
    kReal = 4,
    kString = 5,
    kArray = 6,
    kObject = 7,
};

struct Value;
struct Member;

struct String {
    std::string* impl;
};
struct Array {
    std::vector<Value*>* impl;
};
struct Object {
    std::vector<Member>* impl;
};

// sce::Json::Value as laid out by the SDK (Kyty libJson2.cpp): 32 bytes, the type word at +28.
struct Value {
    Value* parent;
    void* rootparam;
    union {
        bool boolean;
        std::int64_t integer;
        std::uint64_t uinteger;
        double real;
        String* string;
        Array* array;
        Object* object;
    };
    char padding[4];
    std::uint32_t type;
};
static_assert(sizeof(Value) == 32 && offsetof(Value, integer) == 16 && offsetof(Value, type) == 28);
static_assert(sizeof(String) == 8 && sizeof(Array) == 8 && sizeof(Object) == 8);

struct Member {
    std::string key;
    Value* value;
};

// sce::Json::InitParameter2 (Kyty / AnyPS5 agree): allocator, user data, file buffer size, special float format.
struct InitParameter2 {
    void* allocator;
    void* userData;
    std::size_t fileBufferSize;
    std::uint32_t specialFloatFormatType;
    std::uint32_t reserved[3];
};
static_assert(sizeof(InitParameter2) == 0x28 && offsetof(InitParameter2, specialFloatFormatType) == 0x18);

struct LibraryState {
    std::mutex mutex;
    bool initialized = false;
    void* allocator = nullptr;
    void* allocatorUserData = nullptr;
    std::size_t fileBufferSize = 0;
    std::uint32_t specialFloatFormatType = 0;
};

LibraryState& State() {
    static LibraryState state;
    return state;
}

// ---- value tree ---------------------------------------------------------------------------------------------

void Reset(Value* v) {
    v->parent = nullptr;
    v->rootparam = nullptr;
    v->uinteger = 0;
    std::memset(v->padding, 0, sizeof(v->padding));
    v->type = kNull;
}

void Release(Value* v);

void DeleteHeapValue(Value* v) {
    if (v == nullptr) return;
    Release(v);
    delete v;
}

void DestroyArrayItems(std::vector<Value*>* items) {
    if (items == nullptr) return;
    for (Value* item : *items) DeleteHeapValue(item);
    items->clear();
}

void DestroyMembers(std::vector<Member>* members) {
    if (members == nullptr) return;
    for (Member& m : *members) DeleteHeapValue(m.value);
    members->clear();
}

// Frees the payload of v and makes it null (keeping parent/rootparam).
void Release(Value* v) {
    switch (v->type) {
        case kString:
            if (v->string != nullptr) {
                delete v->string->impl;
                delete v->string;
            }
            break;
        case kArray:
            if (v->array != nullptr) {
                DestroyArrayItems(v->array->impl);
                delete v->array->impl;
                delete v->array;
            }
            break;
        case kObject:
            if (v->object != nullptr) {
                DestroyMembers(v->object->impl);
                delete v->object->impl;
                delete v->object;
            }
            break;
        default: break;
    }
    v->uinteger = 0;
    v->type = kNull;
}

Value* NewHeapValue(Value* parent) {
    auto* v = new Value;
    Reset(v);
    v->parent = parent;
    return v;
}

void CopyPayload(Value* dst, const Value* src);

std::vector<Value*>* CopyItems(const std::vector<Value*>& src, Value* parent) {
    auto* items = new std::vector<Value*>();
    items->reserve(src.size());
    try {
        for (const Value* item : src) {
            Value* copy = NewHeapValue(parent);
            items->push_back(copy);
            CopyPayload(copy, item);
        }
    } catch (...) {
        DestroyArrayItems(items);
        delete items;
        throw;
    }
    return items;
}

std::vector<Member>* CopyMembers(const std::vector<Member>& src, Value* parent) {
    auto* members = new std::vector<Member>();
    members->reserve(src.size());
    try {
        for (const Member& m : src) {
            members->push_back({m.key, nullptr});
            members->back().value = NewHeapValue(parent);
            CopyPayload(members->back().value, m.value);
        }
    } catch (...) {
        DestroyMembers(members);
        delete members;
        throw;
    }
    return members;
}

// Builds a deep copy of src's payload into dst (dst must be null). Children's parent is dst.
void CopyPayload(Value* dst, const Value* src) {
    switch (src->type) {
        case kBoolean: dst->boolean = src->boolean; break;
        case kInteger: dst->integer = src->integer; break;
        case kUInteger: dst->uinteger = src->uinteger; break;
        case kReal: dst->real = src->real; break;
        case kString: dst->string = new String{new std::string(*src->string->impl)}; break;
        case kArray: {
            auto* items = CopyItems(*src->array->impl, dst);
            dst->array = new Array{items};
            break;
        }
        case kObject: {
            auto* members = CopyMembers(*src->object->impl, dst);
            dst->object = new Object{members};
            break;
        }
        default: dst->uinteger = 0; break;
    }
    dst->type = src->type;
}

// Assignment that tolerates src being dst itself or one of dst's descendants: copy first, then replace.
void Assign(Value* dst, const Value* src) {
    if (dst == src) return;
    Value tmp;
    Reset(&tmp);
    CopyPayload(&tmp, src);
    Release(dst);
    dst->uinteger = tmp.uinteger;
    dst->type = tmp.type;
    // Re-parent the moved children.
    if (dst->type == kArray)
        for (Value* item : *dst->array->impl) item->parent = dst;
    if (dst->type == kObject)
        for (Member& m : *dst->object->impl) m.value->parent = dst;
}

void SetEmpty(Value* v, std::uint32_t type) {
    Release(v);
    switch (type) {
        case kString: v->string = new String{new std::string()}; break;
        case kArray: v->array = new Array{new std::vector<Value*>()}; break;
        case kObject: v->object = new Object{new std::vector<Member>()}; break;
        default: v->uinteger = 0; break;
    }
    v->type = type <= kObject ? type : kNull;
}

// Static defaults returned by typed getters on a mismatched value and by misses of operator[].
const Value* DefaultValue(std::uint32_t type) {
    static Value values[8];
    static std::once_flag once;
    std::call_once(once, [] {
        for (std::uint32_t t = 0; t < 8; ++t) {
            Reset(&values[t]);
            SetEmpty(&values[t], t);
        }
    });
    return &values[type <= kObject ? type : kNull];
}

Member* FindMember(std::vector<Member>& members, const std::string& key) {
    for (Member& m : members)
        if (m.key == key) return &m;
    return nullptr;
}

// ---- serializer ---------------------------------------------------------------------------------------------

void AppendEscaped(std::string& out, const std::string& text) {
    out += '"';
    for (const unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                    out += buffer;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}

// Shortest %.{15..17}g text that parses back to the same double; always looks like a real ("1.0", not "1").
std::string RealText(double value) {
    char buffer[40];
    for (int precision = 15; precision <= 17; ++precision) {
        std::snprintf(buffer, sizeof(buffer), "%.*g", precision, value);
        if (std::strtod(buffer, nullptr) == value) break;
    }
    std::string text(buffer);
    if (text.find_first_of(".eEn") == std::string::npos) text += ".0";
    return text;
}

int Serialize(std::string& out, const Value* v) {
    switch (v->type) {
        case kNull: out += "null"; return 0;
        case kBoolean: out += v->boolean ? "true" : "false"; return 0;
        case kInteger: out += std::to_string(v->integer); return 0;
        case kUInteger: out += std::to_string(v->uinteger); return 0;
        case kReal:
            if (!std::isfinite(v->real)) return SCE_JSON_ERROR_SPECIAL_FLOAT;
            out += RealText(v->real);
            return 0;
        case kString: AppendEscaped(out, *v->string->impl); return 0;
        case kArray: {
            out += '[';
            bool first = true;
            for (const Value* item : *v->array->impl) {
                if (!first) out += ',';
                first = false;
                if (const int error = Serialize(out, item)) return error;
            }
            out += ']';
            return 0;
        }
        case kObject: {
            out += '{';
            bool first = true;
            for (const Member& m : *v->object->impl) {
                if (!first) out += ',';
                first = false;
                AppendEscaped(out, m.key);
                out += ':';
                if (const int error = Serialize(out, m.value)) return error;
            }
            out += '}';
            return 0;
        }
        default: break;
    }
    return SCE_JSON_ERROR_INVALID_ARGUMENT;
}

// ---- parser -------------------------------------------------------------------------------------------------

class Parser {
public:
    Parser(const char* text, std::size_t size) : _p(text), _end(text) {
        // A NUL byte terminates the input inside the given size.
        const void* nul = std::memchr(text, '\0', size);
        _end = nul != nullptr ? static_cast<const char*>(nul) : text + size;
    }

    // 0 or an SCE_JSON_ERROR_*; out must be a null value.
    int Document(Value* out) {
        SkipSpace();
        if (const int error = ParseValue(out)) return error;
        SkipSpace();
        return _p == _end ? 0 : SCE_JSON_ERROR_PARSE_INVALID_CHAR;
    }

private:
    static constexpr int kMaxDepth = 512;
    const char* _p;
    const char* _end;
    int _depth = 0;

    void SkipSpace() {
        while (_p < _end && (*_p == ' ' || *_p == '\t' || *_p == '\n' || *_p == '\r')) ++_p;
    }

    bool Literal(const char* word) {
        const std::size_t length = std::strlen(word);
        if (static_cast<std::size_t>(_end - _p) < length || std::memcmp(_p, word, length) != 0) return false;
        _p += length;
        return true;
    }

    bool Hex4(std::uint32_t& code) {
        if (_end - _p < 4) return false;
        code = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = *_p++;
            code <<= 4;
            if (c >= '0' && c <= '9') code |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') code |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') code |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    static void AppendUtf8(std::string& out, std::uint32_t code) {
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xC0 | (code >> 6));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xE0 | (code >> 12));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (code >> 18));
            out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        }
    }

    bool StringToken(std::string& out) {
        if (_p >= _end || *_p != '"') return false;
        ++_p;
        while (_p < _end && *_p != '"') {
            const char c = *_p++;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (_p >= _end) return false;
            switch (*_p++) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    std::uint32_t code = 0;
                    if (!Hex4(code)) return false;
                    if (code >= 0xD800 && code < 0xDC00) {
                        std::uint32_t low = 0;
                        if (!Literal("\\u") || !Hex4(low) || low < 0xDC00 || low >= 0xE000) return false;
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    } else if (code >= 0xDC00 && code < 0xE000) {
                        return false;
                    }
                    AppendUtf8(out, code);
                    break;
                }
                default: return false;
            }
        }
        if (_p >= _end) return false;
        ++_p;
        return true;
    }

    int Number(Value* out) {
        const char* start = _p;
        if (_p < _end && *_p == '-') ++_p;
        if (_p >= _end || *_p < '0' || *_p > '9') return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
        if (*_p == '0') ++_p;
        else
            while (_p < _end && *_p >= '0' && *_p <= '9') ++_p;
        bool integral = true;
        if (_p < _end && *_p == '.') {
            integral = false;
            ++_p;
            if (_p >= _end || *_p < '0' || *_p > '9') return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
            while (_p < _end && *_p >= '0' && *_p <= '9') ++_p;
        }
        if (_p < _end && (*_p == 'e' || *_p == 'E')) {
            integral = false;
            ++_p;
            if (_p < _end && (*_p == '+' || *_p == '-')) ++_p;
            if (_p >= _end || *_p < '0' || *_p > '9') return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
            while (_p < _end && *_p >= '0' && *_p <= '9') ++_p;
        }
        const std::string text(start, _p);
        if (integral) {
            errno = 0;
            if (text[0] == '-') {
                const long long value = std::strtoll(text.c_str(), nullptr, 10);
                if (errno == 0) {
                    out->type = kInteger;
                    out->integer = value;
                    return 0;
                }
            } else {
                const unsigned long long value = std::strtoull(text.c_str(), nullptr, 10);
                if (errno == 0) {
                    if (value <= static_cast<unsigned long long>(INT64_MAX)) {
                        out->type = kInteger;
                        out->integer = static_cast<std::int64_t>(value);
                    } else {
                        out->type = kUInteger;
                        out->uinteger = value;
                    }
                    return 0;
                }
            }
        }
        const double real = std::strtod(text.c_str(), nullptr);
        if (!std::isfinite(real)) return SCE_JSON_ERROR_SPECIAL_FLOAT;
        out->type = kReal;
        out->real = real;
        return 0;
    }

    int ParseValue(Value* out) {
        if (_p >= _end) return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
        switch (*_p) {
            case 'n': return Literal("null") ? 0 : SCE_JSON_ERROR_PARSE_INVALID_CHAR;
            case 't':
                if (!Literal("true")) return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
                out->type = kBoolean;
                out->boolean = true;
                return 0;
            case 'f':
                if (!Literal("false")) return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
                out->type = kBoolean;
                out->boolean = false;
                return 0;
            case '"': {
                std::string text;
                if (!StringToken(text)) return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
                out->string = new String{new std::string(std::move(text))};
                out->type = kString;
                return 0;
            }
            case '[': return ParseArray(out);
            case '{': return ParseObject(out);
            default: return Number(out);
        }
    }

    int ParseArray(Value* out) {
        if (_depth == kMaxDepth) return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
        ++_p;
        ++_depth;
        SetEmpty(out, kArray);
        auto& items = *out->array->impl;
        SkipSpace();
        if (_p < _end && *_p == ']') {
            ++_p;
            --_depth;
            return 0;
        }
        for (;;) {
            SkipSpace();
            items.push_back(NewHeapValue(out));
            if (const int error = ParseValue(items.back())) return error;
            SkipSpace();
            if (_p < _end && *_p == ',') {
                ++_p;
                continue;
            }
            if (_p < _end && *_p == ']') {
                ++_p;
                --_depth;
                return 0;
            }
            return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
        }
    }

    int ParseObject(Value* out) {
        if (_depth == kMaxDepth) return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
        ++_p;
        ++_depth;
        SetEmpty(out, kObject);
        auto& members = *out->object->impl;
        SkipSpace();
        if (_p < _end && *_p == '}') {
            ++_p;
            --_depth;
            return 0;
        }
        for (;;) {
            SkipSpace();
            std::string key;
            if (!StringToken(key)) return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
            SkipSpace();
            if (_p >= _end || *_p != ':') return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
            ++_p;
            SkipSpace();
            Value* slot = NewHeapValue(out);
            if (const int error = ParseValue(slot)) {
                DeleteHeapValue(slot);
                return error;
            }
            if (Member* existing = FindMember(members, key)) {
                DeleteHeapValue(existing->value);
                existing->value = slot;
            } else {
                try {
                    members.push_back({std::move(key), slot});
                } catch (...) {
                    DeleteHeapValue(slot);
                    throw;
                }
            }
            SkipSpace();
            if (_p < _end && *_p == ',') {
                ++_p;
                continue;
            }
            if (_p < _end && *_p == '}') {
                ++_p;
                --_depth;
                return 0;
            }
            return SCE_JSON_ERROR_PARSE_INVALID_CHAR;
        }
    }
};

// sce::Json::MemAllocator base vtable: [offset-to-top, typeinfo, ~D1, ~D0, allocate, deallocate, notifyError].
// The base class is abstract; every slot a guest could reach through a base-only object aborts loudly.
[[noreturn]] void MemAllocatorPureVirtual() { NotImplemented_nid_no_patch("sce::Json::MemAllocator: pure virtual call"); }
void* const kMemAllocatorVtable[] = {
    nullptr,
    nullptr,
    reinterpret_cast<void*>(&MemAllocatorPureVirtual),
    reinterpret_cast<void*>(&MemAllocatorPureVirtual),
    reinterpret_cast<void*>(&MemAllocatorPureVirtual),
    reinterpret_cast<void*>(&MemAllocatorPureVirtual),
    reinterpret_cast<void*>(&MemAllocatorPureVirtual),
};

void ConstructValue(Value* self) { Reset(self); }

}  // namespace

extern "C" {

// ---- MemAllocator / InitParameter2 / Initializer ------------------------------------------------------------

void APS5_VABI _ZN3sce4Json12MemAllocatorC2Ev(void* self) { *static_cast<void* const**>(self) = &kMemAllocatorVtable[2]; }
void APS5_VABI _ZN3sce4Json12MemAllocatorD2Ev(void* self) { *static_cast<void* const**>(self) = &kMemAllocatorVtable[2]; }

void APS5_VABI _ZN3sce4Json14InitParameter2C1Ev(InitParameter2* self) { std::memset(self, 0, sizeof(*self)); }
void APS5_VABI _ZN3sce4Json14InitParameter212setAllocatorEPNS0_12MemAllocatorEPv(InitParameter2* self, void* allocator, void* userData) {
    self->allocator = allocator;
    self->userData = userData;
}
void APS5_VABI _ZN3sce4Json14InitParameter217setFileBufferSizeEm(InitParameter2* self, std::size_t size) { self->fileBufferSize = size; }
void APS5_VABI _ZN3sce4Json14InitParameter225setSpecialFloatFormatTypeENS0_22SpecialFloatFormatTypeE(InitParameter2* self, std::uint32_t type) {
    self->specialFloatFormatType = type;
}

// Initializer carries no per-object state here (the library state is global, as on the console).
void APS5_VABI _ZN3sce4Json11InitializerC1Ev(void* self) { (void)self; }
void APS5_VABI _ZN3sce4Json11InitializerD1Ev(void* self) { (void)self; }

int APS5_VABI _ZN3sce4Json11Initializer10initializeEPKNS0_14InitParameter2E(void* self, const InitParameter2* parameter) {
    (void)self;
    if (parameter == nullptr) return SCE_JSON_ERROR_INVALID_ARGUMENT;
    auto& state = State();
    std::lock_guard lock(state.mutex);
    if (state.initialized) return SCE_JSON_ERROR_MULTIPLEINIT;
    state.initialized = true;
    state.allocator = parameter->allocator;
    state.allocatorUserData = parameter->userData;
    state.fileBufferSize = parameter->fileBufferSize;
    state.specialFloatFormatType = parameter->specialFloatFormatType;
    return 0;
}

int APS5_VABI _ZN3sce4Json11Initializer9terminateEv(void* self) {
    (void)self;
    auto& state = State();
    std::lock_guard lock(state.mutex);
    if (!state.initialized) return SCE_JSON_ERROR_NOINIT;
    state.initialized = false;
    state.allocator = nullptr;
    state.allocatorUserData = nullptr;
    return 0;
}

// ---- String -------------------------------------------------------------------------------------------------

void APS5_VABI _ZN3sce4Json6StringC1Ev(String* self) { self->impl = new std::string(); }
void APS5_VABI _ZN3sce4Json6StringC1EPKc(String* self, const char* text) { self->impl = new std::string(text != nullptr ? text : ""); }
void APS5_VABI _ZN3sce4Json6StringC1ERKS1_(String* self, const String* other) { self->impl = new std::string(*other->impl); }
void APS5_VABI _ZN3sce4Json6StringD1Ev(String* self) {
    delete self->impl;
    self->impl = nullptr;
}
String* APS5_VABI _ZN3sce4Json6StringaSERKS1_(String* self, const String* other) {
    if (self != other) *self->impl = *other->impl;
    return self;
}
const char* APS5_VABI _ZNK3sce4Json6String5c_strEv(const String* self) { return self->impl->c_str(); }
std::size_t APS5_VABI _ZNK3sce4Json6String6lengthEv(const String* self) { return self->impl->size(); }
bool APS5_VABI _ZNK3sce4Json6String5emptyEv(const String* self) { return self->impl->empty(); }

// ---- Array --------------------------------------------------------------------------------------------------

void APS5_VABI _ZN3sce4Json5ArrayC1Ev(Array* self) { self->impl = new std::vector<Value*>(); }
void APS5_VABI _ZN3sce4Json5ArrayC1ERKS1_(Array* self, const Array* other) { self->impl = CopyItems(*other->impl, nullptr); }
void APS5_VABI _ZN3sce4Json5ArrayD1Ev(Array* self) {
    DestroyArrayItems(self->impl);
    delete self->impl;
    self->impl = nullptr;
}
void APS5_VABI _ZN3sce4Json5Array9push_backERKNS0_5ValueE(Array* self, const Value* value) {
    Value* copy = NewHeapValue(nullptr);
    try {
        CopyPayload(copy, value);
        self->impl->push_back(copy);
    } catch (...) {
        DeleteHeapValue(copy);
        throw;
    }
}
std::size_t APS5_VABI _ZNK3sce4Json5Array4sizeEv(const Array* self) { return self->impl->size(); }
bool APS5_VABI _ZNK3sce4Json5Array5emptyEv(const Array* self) { return self->impl->empty(); }
void APS5_VABI _ZN3sce4Json5Array5clearEv(Array* self) { DestroyArrayItems(self->impl); }
const Value* APS5_VABI _ZNK3sce4Json5Array4backEv(const Array* self) {
    return self->impl->empty() ? DefaultValue(kNull) : self->impl->back();
}

// ---- Object -------------------------------------------------------------------------------------------------

void APS5_VABI _ZN3sce4Json6ObjectC1Ev(Object* self) { self->impl = new std::vector<Member>(); }
void APS5_VABI _ZN3sce4Json6ObjectC1ERKS1_(Object* self, const Object* other) { self->impl = CopyMembers(*other->impl, nullptr); }
void APS5_VABI _ZN3sce4Json6ObjectD1Ev(Object* self) {
    DestroyMembers(self->impl);
    delete self->impl;
    self->impl = nullptr;
}
Object* APS5_VABI _ZN3sce4Json6ObjectaSERKS1_(Object* self, const Object* other) {
    if (self == other) return self;
    auto* copy = CopyMembers(*other->impl, nullptr);
    DestroyMembers(self->impl);
    delete self->impl;
    self->impl = copy;
    return self;
}
// Inserts a null member when the key is missing (std::map::operator[] semantics).
Value* APS5_VABI _ZN3sce4Json6ObjectixERKNS0_6StringE(Object* self, const String* key) {
    if (Member* m = FindMember(*self->impl, *key->impl)) return m->value;
    Value* slot = NewHeapValue(nullptr);
    try {
        self->impl->push_back({*key->impl, slot});
    } catch (...) {
        DeleteHeapValue(slot);
        throw;
    }
    return slot;
}
std::size_t APS5_VABI _ZNK3sce4Json6Object4sizeEv(const Object* self) { return self->impl->size(); }
bool APS5_VABI _ZNK3sce4Json6Object5emptyEv(const Object* self) { return self->impl->empty(); }
void APS5_VABI _ZN3sce4Json6Object5clearEv(Object* self) { DestroyMembers(self->impl); }

// ---- Value: construction / assignment -----------------------------------------------------------------------

void APS5_VABI _ZN3sce4Json5ValueC1Ev(Value* self) { ConstructValue(self); }
void APS5_VABI _ZN3sce4Json5ValueD1Ev(Value* self) {
    Release(self);
    Reset(self);
}
void APS5_VABI _ZN3sce4Json5ValueC1ERKS1_(Value* self, const Value* other) {
    ConstructValue(self);
    CopyPayload(self, other);
}
void APS5_VABI _ZN3sce4Json5ValueC1Eb(Value* self, bool value) {
    ConstructValue(self);
    self->boolean = value;
    self->type = kBoolean;
}
void APS5_VABI _ZN3sce4Json5ValueC1El(Value* self, std::int64_t value) {
    ConstructValue(self);
    self->integer = value;
    self->type = kInteger;
}
void APS5_VABI _ZN3sce4Json5ValueC1Em(Value* self, std::uint64_t value) {
    ConstructValue(self);
    self->uinteger = value;
    self->type = kUInteger;
}
void APS5_VABI _ZN3sce4Json5ValueC1Ed(Value* self, double value) {
    ConstructValue(self);
    self->real = value;
    self->type = kReal;
}
void APS5_VABI _ZN3sce4Json5ValueC1EPKc(Value* self, const char* text) {
    ConstructValue(self);
    self->string = new String{new std::string(text != nullptr ? text : "")};
    self->type = kString;
}
void APS5_VABI _ZN3sce4Json5ValueC1ERKNS0_6StringE(Value* self, const String* text) {
    ConstructValue(self);
    self->string = new String{new std::string(*text->impl)};
    self->type = kString;
}
void APS5_VABI _ZN3sce4Json5ValueC1ENS0_9ValueTypeE(Value* self, std::uint32_t type) {
    ConstructValue(self);
    SetEmpty(self, type);
}
void APS5_VABI _ZN3sce4Json5ValueC1ERKNS0_5ArrayE(Value* self, const Array* array) {
    ConstructValue(self);
    auto* items = CopyItems(*array->impl, self);
    self->array = new Array{items};
    self->type = kArray;
}
void APS5_VABI _ZN3sce4Json5ValueC1ERKNS0_6ObjectE(Value* self, const Object* object) {
    ConstructValue(self);
    auto* members = CopyMembers(*object->impl, self);
    self->object = new Object{members};
    self->type = kObject;
}
Value* APS5_VABI _ZN3sce4Json5ValueaSERKS1_(Value* self, const Value* other) {
    Assign(self, other);
    return self;
}

// set(...) returns 0 (int, as the SDK declares it).
int APS5_VABI _ZN3sce4Json5Value3setERKS1_(Value* self, const Value* other) {
    Assign(self, other);
    return 0;
}
int APS5_VABI _ZN3sce4Json5Value3setENS0_9ValueTypeE(Value* self, std::uint32_t type) {
    if (type > kObject) return SCE_JSON_ERROR_INVALID_ARGUMENT;
    SetEmpty(self, type);
    return 0;
}
int APS5_VABI _ZN3sce4Json5Value3setEb(Value* self, bool value) {
    Release(self);
    self->boolean = value;
    self->type = kBoolean;
    return 0;
}
int APS5_VABI _ZN3sce4Json5Value3setEl(Value* self, std::int64_t value) {
    Release(self);
    self->integer = value;
    self->type = kInteger;
    return 0;
}
int APS5_VABI _ZN3sce4Json5Value3setEm(Value* self, std::uint64_t value) {
    Release(self);
    self->uinteger = value;
    self->type = kUInteger;
    return 0;
}
int APS5_VABI _ZN3sce4Json5Value3setEd(Value* self, double value) {
    Release(self);
    self->real = value;
    self->type = kReal;
    return 0;
}
int APS5_VABI _ZN3sce4Json5Value3setERKNS0_6StringE(Value* self, const String* text) {
    auto* copy = new String{new std::string(*text->impl)};  // text may live inside self
    Release(self);
    self->string = copy;
    self->type = kString;
    return 0;
}
int APS5_VABI _ZN3sce4Json5Value3setERKNS0_5ArrayE(Value* self, const Array* array) {
    Value tmp;
    Reset(&tmp);
    _ZN3sce4Json5ValueC1ERKNS0_5ArrayE(&tmp, array);
    Assign(self, &tmp);
    Release(&tmp);
    return 0;
}
int APS5_VABI _ZN3sce4Json5Value3setERKNS0_6ObjectE(Value* self, const Object* object) {
    Value tmp;
    Reset(&tmp);
    _ZN3sce4Json5ValueC1ERKNS0_6ObjectE(&tmp, object);
    Assign(self, &tmp);
    Release(&tmp);
    return 0;
}
void APS5_VABI _ZN3sce4Json5Value5clearEv(Value* self) { Release(self); }

// ---- Value: access ------------------------------------------------------------------------------------------

std::uint32_t APS5_VABI _ZNK3sce4Json5Value7getTypeEv(const Value* self) { return self->type; }
const bool* APS5_VABI _ZNK3sce4Json5Value10getBooleanEv(const Value* self) {
    return self->type == kBoolean ? &self->boolean : &DefaultValue(kBoolean)->boolean;
}
const std::int64_t* APS5_VABI _ZNK3sce4Json5Value10getIntegerEv(const Value* self) {
    if (self->type == kInteger || (self->type == kUInteger && self->uinteger <= static_cast<std::uint64_t>(INT64_MAX)))
        return &self->integer;  // same storage, identical bits when representable
    return &DefaultValue(kInteger)->integer;
}
const std::uint64_t* APS5_VABI _ZNK3sce4Json5Value11getUIntegerEv(const Value* self) {
    if (self->type == kUInteger || (self->type == kInteger && self->integer >= 0)) return &self->uinteger;
    return &DefaultValue(kUInteger)->uinteger;
}
const double* APS5_VABI _ZNK3sce4Json5Value7getRealEv(const Value* self) {
    if (self->type == kReal) return &self->real;
    // An integral value read as real: converted into per-thread storage (the value itself stays integral).
    thread_local double converted;
    if (self->type == kInteger) {
        converted = static_cast<double>(self->integer);
        return &converted;
    }
    if (self->type == kUInteger) {
        converted = static_cast<double>(self->uinteger);
        return &converted;
    }
    return &DefaultValue(kReal)->real;
}
const String* APS5_VABI _ZNK3sce4Json5Value9getStringEv(const Value* self) {
    return self->type == kString ? self->string : DefaultValue(kString)->string;
}
const Array* APS5_VABI _ZNK3sce4Json5Value8getArrayEv(const Value* self) {
    return self->type == kArray ? self->array : DefaultValue(kArray)->array;
}
const Object* APS5_VABI _ZNK3sce4Json5Value9getObjectEv(const Value* self) {
    return self->type == kObject ? self->object : DefaultValue(kObject)->object;
}
std::size_t APS5_VABI _ZNK3sce4Json5Value5countEv(const Value* self) {
    if (self->type == kArray) return self->array->impl->size();
    if (self->type == kObject) return self->object->impl->size();
    return 0;
}
const Value* APS5_VABI _ZNK3sce4Json5ValueixEPKc(const Value* self, const char* key) {
    if (self->type == kObject && key != nullptr)
        for (const Member& m : *self->object->impl)
            if (m.key == key) return m.value;
    return DefaultValue(kNull);
}
const Value* APS5_VABI _ZNK3sce4Json5ValueixEm(const Value* self, std::size_t index) {
    if (self->type == kArray && index < self->array->impl->size()) return (*self->array->impl)[index];
    return DefaultValue(kNull);
}
Value* APS5_VABI _ZN3sce4Json5Value10referValueERKNS0_6StringE(Value* self, const String* key) {
    if (self->type != kObject) return nullptr;
    Member* m = FindMember(*self->object->impl, *key->impl);
    return m != nullptr ? m->value : nullptr;
}
Value* APS5_VABI _ZN3sce4Json5Value10referValueEm(Value* self, std::size_t index) {
    if (self->type != kArray || index >= self->array->impl->size()) return nullptr;
    return (*self->array->impl)[index];
}
// A null value becomes an empty container; any other type is not that container (nullptr).
Array* APS5_VABI _ZN3sce4Json5Value10referArrayEv(Value* self) {
    if (self->type == kNull) SetEmpty(self, kArray);
    return self->type == kArray ? self->array : nullptr;
}
Object* APS5_VABI _ZN3sce4Json5Value11referObjectEv(Value* self) {
    if (self->type == kNull) SetEmpty(self, kObject);
    return self->type == kObject ? self->object : nullptr;
}

// ---- serialize / parse --------------------------------------------------------------------------------------

int APS5_VABI _ZN3sce4Json5Value9serializeERNS0_6StringE(Value* self, String* out) {
    try {
        std::string text;
        if (const int error = Serialize(text, self)) return error;
        *out->impl = std::move(text);
        return 0;
    } catch (const std::bad_alloc&) {
        return SCE_JSON_ERROR_NOMEM;
    }
}

// A string value converts to its text; anything else to its JSON serialization.
int APS5_VABI _ZNK3sce4Json5Value8toStringERNS0_6StringE(const Value* self, String* out) {
    try {
        if (self->type == kString) {
            *out->impl = *self->string->impl;
            return 0;
        }
        std::string text;
        if (const int error = Serialize(text, self)) return error;
        *out->impl = std::move(text);
        return 0;
    } catch (const std::bad_alloc&) {
        return SCE_JSON_ERROR_NOMEM;
    }
}

int APS5_VABI _ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm(Value* out, const char* text, std::size_t size) {
    if (out == nullptr || text == nullptr) return SCE_JSON_ERROR_INVALID_ARGUMENT;
    {
        auto& state = State();
        std::lock_guard lock(state.mutex);
        if (!state.initialized) return SCE_JSON_ERROR_NOINIT;
    }
    Value parsed;
    Reset(&parsed);
    int result;
    try {
        result = Parser(text, size).Document(&parsed);
    } catch (const std::bad_alloc&) {
        result = SCE_JSON_ERROR_NOMEM;
    }
    if (result != 0) {
        Release(&parsed);
        return result;
    }
    Release(out);
    out->uinteger = parsed.uinteger;
    out->type = parsed.type;
    if (out->type == kArray)
        for (Value* item : *out->array->impl) item->parent = out;
    if (out->type == kObject)
        for (Member& m : *out->object->impl) m.value->parent = out;
    return 0;
}

}  // extern "C"

// NIDs: evidence/tools/nid.py of each mangled name (checked against Kyty libJson2.cpp and the title's import list).
APS5_EXPORT("-hJRce8wn1U", _ZN3sce4Json12MemAllocatorC2Ev);
APS5_EXPORT("OcAgPxcq5Vk", _ZN3sce4Json12MemAllocatorD2Ev);
APS5_EXPORT("WSOuge5IsCg", _ZN3sce4Json14InitParameter2C1Ev);
APS5_EXPORT("I2QC8PYhJWY", _ZN3sce4Json14InitParameter212setAllocatorEPNS0_12MemAllocatorEPv);
APS5_EXPORT("Eu95jmqn5Rw", _ZN3sce4Json14InitParameter217setFileBufferSizeEm);
APS5_EXPORT("WVZBP4IyM+E", _ZN3sce4Json14InitParameter225setSpecialFloatFormatTypeENS0_22SpecialFloatFormatTypeE);
APS5_EXPORT("cK6bYHf-Q5E", _ZN3sce4Json11InitializerC1Ev);
APS5_EXPORT("RujUxbr3haM", _ZN3sce4Json11InitializerD1Ev);
APS5_EXPORT("IXW-z8pggfg", _ZN3sce4Json11Initializer10initializeEPKNS0_14InitParameter2E);
APS5_EXPORT("PR5k1penBLM", _ZN3sce4Json11Initializer9terminateEv);
APS5_EXPORT("qSmqLXXCPas", _ZN3sce4Json6StringC1Ev);
APS5_EXPORT("9KUZFjI1IxA", _ZN3sce4Json6StringC1EPKc);
APS5_EXPORT("0CAesfH963Q", _ZN3sce4Json6StringC1ERKS1_);
APS5_EXPORT("cG1VE2HMl6c", _ZN3sce4Json6StringD1Ev);
APS5_EXPORT("cn9svYGWKDQ", _ZN3sce4Json6StringaSERKS1_);
APS5_EXPORT("L1KAkYWml-M", _ZNK3sce4Json6String5c_strEv);
APS5_EXPORT("EUH+EmT-v9E", _ZNK3sce4Json6String6lengthEv);
APS5_EXPORT("wM4LO2iK3s8", _ZNK3sce4Json6String5emptyEv);
APS5_EXPORT("JP-PtKMiI1E", _ZN3sce4Json5ArrayC1Ev);
APS5_EXPORT("bI5AGFMydrA", _ZN3sce4Json5ArrayC1ERKS1_);
APS5_EXPORT("HJ8GpRT1aiw", _ZN3sce4Json5ArrayD1Ev);
APS5_EXPORT("zQtLRTqceMY", _ZN3sce4Json5Array9push_backERKNS0_5ValueE);
APS5_EXPORT("rQGJeNjOuUk", _ZNK3sce4Json5Array4sizeEv);
APS5_EXPORT("9uP25i6ipno", _ZNK3sce4Json5Array5emptyEv);
APS5_EXPORT("qVOSuDRHCpA", _ZN3sce4Json5Array5clearEv);
APS5_EXPORT("bAM9Qwofus0", _ZNK3sce4Json5Array4backEv);
APS5_EXPORT("OJPTonqdg0I", _ZN3sce4Json6ObjectC1Ev);
APS5_EXPORT("a+W7HHlwpBs", _ZN3sce4Json6ObjectC1ERKS1_);
APS5_EXPORT("5JmzZt8twAo", _ZN3sce4Json6ObjectD1Ev);
APS5_EXPORT("urOpESTBZmo", _ZN3sce4Json6ObjectaSERKS1_);
APS5_EXPORT("ERuf9y0DY84", _ZN3sce4Json6ObjectixERKNS0_6StringE);
APS5_EXPORT("fSGHm9RjN5U", _ZNK3sce4Json6Object4sizeEv);
APS5_EXPORT("i2l3IYvQ9UE", _ZNK3sce4Json6Object5emptyEv);
APS5_EXPORT("oH8aBmLU+fc", _ZN3sce4Json6Object5clearEv);
APS5_EXPORT("qBMjqyBn3OM", _ZN3sce4Json5ValueC1Ev);
APS5_EXPORT("WTtYf+cNnXI", _ZN3sce4Json5ValueD1Ev);
APS5_EXPORT("fSb2oQTNrgA", _ZN3sce4Json5ValueC1ERKS1_);
APS5_EXPORT("UeuWT+yNdCQ", _ZN3sce4Json5ValueC1Eb);
APS5_EXPORT("0lLK8+kDqmE", _ZN3sce4Json5ValueC1El);
APS5_EXPORT("x4AUdbhpRB0", _ZN3sce4Json5ValueC1Em);
APS5_EXPORT("sOmU4vnx3s0", _ZN3sce4Json5ValueC1Ed);
APS5_EXPORT("b9V6fmppLXY", _ZN3sce4Json5ValueC1EPKc);
APS5_EXPORT("sZIoMRGO+jk", _ZN3sce4Json5ValueC1ERKNS0_6StringE);
APS5_EXPORT("CbrT3dwDILo", _ZN3sce4Json5ValueC1ENS0_9ValueTypeE);
APS5_EXPORT("iZeYfOxtMRg", _ZN3sce4Json5ValueC1ERKNS0_5ArrayE);
APS5_EXPORT("3xUXnmUkXfo", _ZN3sce4Json5ValueC1ERKNS0_6ObjectE);
APS5_EXPORT("4zrm6VrgIAw", _ZN3sce4Json5ValueaSERKS1_);
APS5_EXPORT("XL8+BUqjB1w", _ZN3sce4Json5Value3setERKS1_);
APS5_EXPORT("IKQimvG9Wqs", _ZN3sce4Json5Value3setENS0_9ValueTypeE);
APS5_EXPORT("5yHuiWXo2gg", _ZN3sce4Json5Value3setEb);
APS5_EXPORT("QxVVYhP-mvg", _ZN3sce4Json5Value3setEl);
APS5_EXPORT("SIe1ZmW7e7s", _ZN3sce4Json5Value3setEm);
APS5_EXPORT("BSmWDIkV4w4", _ZN3sce4Json5Value3setEd);
APS5_EXPORT("6l3Bv2gysNc", _ZN3sce4Json5Value3setERKNS0_6StringE);
APS5_EXPORT("195ad-jAsTU", _ZN3sce4Json5Value3setERKNS0_5ArrayE);
APS5_EXPORT("dFCphqnd+a4", _ZN3sce4Json5Value3setERKNS0_6ObjectE);
APS5_EXPORT("FIjXN2TkuTs", _ZN3sce4Json5Value5clearEv);
APS5_EXPORT("SHtAad20YYM", _ZNK3sce4Json5Value7getTypeEv);
APS5_EXPORT("zTwZdI8AZ5Y", _ZNK3sce4Json5Value10getBooleanEv);
APS5_EXPORT("DIxvoy7Ngvk", _ZNK3sce4Json5Value10getIntegerEv);
APS5_EXPORT("sn4HNCtNRzY", _ZNK3sce4Json5Value11getUIntegerEv);
APS5_EXPORT("3qrge7L-AU4", _ZNK3sce4Json5Value7getRealEv);
APS5_EXPORT("epJ6x2LV0kU", _ZNK3sce4Json5Value9getStringEv);
APS5_EXPORT("ONT8As5R1ug", _ZNK3sce4Json5Value8getArrayEv);
APS5_EXPORT("IlsmvBtMkak", _ZNK3sce4Json5Value9getObjectEv);
APS5_EXPORT("RBw+4NukeGQ", _ZNK3sce4Json5Value5countEv);
APS5_EXPORT("HwDt5lD9Bfo", _ZNK3sce4Json5ValueixEPKc);
APS5_EXPORT("XlWbvieLj2M", _ZNK3sce4Json5ValueixEm);
APS5_EXPORT("wLsJlmgEIaI", _ZN3sce4Json5Value10referValueERKNS0_6StringE);
APS5_EXPORT("gLzCc67aTbw", _ZN3sce4Json5Value10referValueEm);
APS5_EXPORT("nM5XqdeXFPw", _ZN3sce4Json5Value10referArrayEv);
APS5_EXPORT("-NxEk7XLkDY", _ZN3sce4Json5Value11referObjectEv);
APS5_EXPORT("R7FDWtcN6f8", _ZN3sce4Json5Value9serializeERNS0_6StringE);
APS5_EXPORT("Ncel8t2Rrpc", _ZNK3sce4Json5Value8toStringERNS0_6StringE);
APS5_EXPORT("S5JxQnoGF3E", _ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm);
