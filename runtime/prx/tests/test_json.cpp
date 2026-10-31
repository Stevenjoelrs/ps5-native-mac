// libSceJson2 (sce::Json): parser, tree, serializer, object layouts and SCE error codes.
#include "minitest.hpp"
#include "nid_pointer.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace {
// Guest-sized storage for the SDK objects (Value 32 bytes, String/Array/Object 8, InitParameter2 0x28).
struct alignas(8) ValueBuf { unsigned char b[32]; };
struct alignas(8) Ptr { void* p; };
struct alignas(8) InitParam { unsigned char b[0x28]; };
constexpr int kInvalidChar = static_cast<int>(0x80848101);
constexpr int kNoInit = static_cast<int>(0x80848110);
constexpr int kMultipleInit = static_cast<int>(0x80848111);
constexpr int kSpecialFloat = static_cast<int>(0x80848114);
constexpr int kInvalidArgument = static_cast<int>(0x80848120);
}  // namespace

extern "C" {
void _ZN3sce4Json12MemAllocatorC2Ev(void*);
void _ZN3sce4Json12MemAllocatorD2Ev(void*);
void _ZN3sce4Json14InitParameter2C1Ev(void*);
void _ZN3sce4Json14InitParameter212setAllocatorEPNS0_12MemAllocatorEPv(void*, void*, void*);
void _ZN3sce4Json14InitParameter217setFileBufferSizeEm(void*, std::size_t);
void _ZN3sce4Json11InitializerC1Ev(void*);
void _ZN3sce4Json11InitializerD1Ev(void*);
int _ZN3sce4Json11Initializer10initializeEPKNS0_14InitParameter2E(void*, const void*);
int _ZN3sce4Json11Initializer9terminateEv(void*);
void _ZN3sce4Json6StringC1Ev(void*);
void _ZN3sce4Json6StringC1EPKc(void*, const char*);
void _ZN3sce4Json6StringD1Ev(void*);
const char* _ZNK3sce4Json6String5c_strEv(const void*);
std::size_t _ZNK3sce4Json6String6lengthEv(const void*);
void _ZN3sce4Json6ObjectC1Ev(void*);
void _ZN3sce4Json6ObjectC1ERKS1_(void*, const void*);
void _ZN3sce4Json6ObjectD1Ev(void*);
void* _ZN3sce4Json6ObjectixERKNS0_6StringE(void*, const void*);
std::size_t _ZNK3sce4Json6Object4sizeEv(const void*);
void _ZN3sce4Json5ArrayC1Ev(void*);
void _ZN3sce4Json5ArrayD1Ev(void*);
void _ZN3sce4Json5Array9push_backERKNS0_5ValueE(void*, const void*);
void _ZN3sce4Json5ValueC1Ev(void*);
void _ZN3sce4Json5ValueD1Ev(void*);
void _ZN3sce4Json5ValueC1ERKS1_(void*, const void*);
void _ZN3sce4Json5ValueC1ERKNS0_6StringE(void*, const void*);
void _ZN3sce4Json5ValueC1El(void*, std::int64_t);
void _ZN3sce4Json5ValueC1Ed(void*, double);
void _ZN3sce4Json5ValueC1EPKc(void*, const char*);
void _ZN3sce4Json5ValueC1ERKNS0_6ObjectE(void*, const void*);
void _ZN3sce4Json5ValueC1ERKNS0_5ArrayE(void*, const void*);
void* _ZN3sce4Json5ValueaSERKS1_(void*, const void*);
int _ZN3sce4Json5Value3setEl(void*, std::int64_t);
int _ZN3sce4Json5Value3setEd(void*, double);
std::uint32_t _ZNK3sce4Json5Value7getTypeEv(const void*);
const bool* _ZNK3sce4Json5Value10getBooleanEv(const void*);
const std::int64_t* _ZNK3sce4Json5Value10getIntegerEv(const void*);
const std::uint64_t* _ZNK3sce4Json5Value11getUIntegerEv(const void*);
const double* _ZNK3sce4Json5Value7getRealEv(const void*);
const void* _ZNK3sce4Json5Value9getStringEv(const void*);
std::size_t _ZNK3sce4Json5Value5countEv(const void*);
const void* _ZNK3sce4Json5ValueixEPKc(const void*, const char*);
const void* _ZNK3sce4Json5ValueixEm(const void*, std::size_t);
void* _ZN3sce4Json5Value11referObjectEv(void*);
int _ZN3sce4Json5Value9serializeERNS0_6StringE(void*, void*);
int _ZNK3sce4Json5Value8toStringERNS0_6StringE(const void*, void*);
int _ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm(void*, const char*, std::size_t);
}

NID_POINTER(json_parse_nid, "S5JxQnoGF3E");
NID_POINTER(json_value_ctor_nid, "qBMjqyBn3OM");

namespace {
struct Library {
    unsigned char init[16]{};
    Library() {
        InitParam p;
        _ZN3sce4Json14InitParameter2C1Ev(&p);
        _ZN3sce4Json11InitializerC1Ev(init);
        CHECK(_ZN3sce4Json11Initializer10initializeEPKNS0_14InitParameter2E(init, &p) == 0);
    }
    ~Library() {
        CHECK(_ZN3sce4Json11Initializer9terminateEv(init) == 0);
        _ZN3sce4Json11InitializerD1Ev(init);
    }
};

std::string Text(const void* jsonString) { return _ZNK3sce4Json6String5c_strEv(jsonString); }

std::string Serialize(void* value) {
    Ptr s;
    _ZN3sce4Json6StringC1Ev(&s);
    const int rc = _ZN3sce4Json5Value9serializeERNS0_6StringE(value, &s);
    std::string out = rc == 0 ? Text(&s) : "<error>";
    _ZN3sce4Json6StringD1Ev(&s);
    return out;
}

int Parse(void* value, const char* text) { return _ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm(value, text, std::strlen(text)); }
}  // namespace

TEST(json_initializer_contract) {
    unsigned char init[16]{};
    InitParam p;
    std::memset(&p, 0xCC, sizeof(p));
    _ZN3sce4Json14InitParameter2C1Ev(&p);
    for (unsigned char byte : p.b) CHECK(byte == 0);
    int allocator_object = 0;
    _ZN3sce4Json14InitParameter212setAllocatorEPNS0_12MemAllocatorEPv(&p, &allocator_object, &p);
    _ZN3sce4Json14InitParameter217setFileBufferSizeEm(&p, 4096);
    void* fields[3];
    std::memcpy(fields, p.b, sizeof(fields));
    CHECK(fields[0] == &allocator_object && fields[1] == &p && reinterpret_cast<std::uintptr_t>(fields[2]) == 4096);

    ValueBuf v;
    _ZN3sce4Json5ValueC1Ev(&v);
    CHECK(Parse(&v, "1") == kNoInit);  // parsing needs the initialized library
    CHECK(_ZN3sce4Json11Initializer9terminateEv(init) == kNoInit);
    CHECK(_ZN3sce4Json11Initializer10initializeEPKNS0_14InitParameter2E(init, nullptr) == kInvalidArgument);
    CHECK(_ZN3sce4Json11Initializer10initializeEPKNS0_14InitParameter2E(init, &p) == 0);
    CHECK(_ZN3sce4Json11Initializer10initializeEPKNS0_14InitParameter2E(init, &p) == kMultipleInit);
    CHECK(Parse(&v, "1") == 0);
    CHECK(_ZN3sce4Json11Initializer9terminateEv(init) == 0);
    CHECK(_ZN3sce4Json11Initializer9terminateEv(init) == kNoInit);
    _ZN3sce4Json5ValueD1Ev(&v);

    // MemAllocator base ctor/dtor install the base vtable pointer (offset 0) and touch nothing else.
    unsigned char allocator[16];
    std::memset(allocator, 0xAB, sizeof(allocator));
    _ZN3sce4Json12MemAllocatorC2Ev(allocator);
    void* vptr = nullptr;
    std::memcpy(&vptr, allocator, sizeof(vptr));
    CHECK(vptr != nullptr && allocator[8] == 0xAB);
    _ZN3sce4Json12MemAllocatorD2Ev(allocator);
}

TEST(json_value_layout) {
    // 32-byte Value with the type word at +28; constructors never write past it.
    unsigned char buf[48];
    std::memset(buf, 0xEE, sizeof(buf));
    _ZN3sce4Json5ValueC1El(buf, -5);
    std::uint32_t type = 0;
    std::int64_t payload = 0;
    std::memcpy(&type, buf + 28, 4);
    std::memcpy(&payload, buf + 16, 8);
    CHECK(type == 2 && payload == -5);
    for (int i = 32; i < 48; ++i) CHECK(buf[i] == 0xEE);
    _ZN3sce4Json5ValueD1Ev(buf);
    std::memcpy(&type, buf + 28, 4);
    CHECK(type == 0);
    // Called through the NID export.
    ValueBuf v;
    Fn<void (*)(void*)>(json_value_ctor_nid)(&v);
    CHECK(_ZNK3sce4Json5Value7getTypeEv(&v) == 0);
}

TEST(json_parse_document) {
    Library lib;
    const char* doc =
        " {\"name\":\"Silent Hill\",\"id\":\"PPSA10112\",\"n\":-42,\"big\":18446744073709551615,"
        "\"pi\":3.25,\"exp\":1e3,\"ok\":true,\"no\":false,\"nil\":null,"
        "\"list\":[1,\"two\",[3],{\"k\":\"v\"}],\"esc\":\"a\\\"b\\\\c\\/d\\n\\u00e9\\ud83d\\ude00\"} \n";
    ValueBuf v;
    _ZN3sce4Json5ValueC1Ev(&v);
    CHECK(Fn<int (*)(void*, const char*, std::size_t)>(json_parse_nid)(&v, doc, std::strlen(doc)) == 0);
    CHECK(_ZNK3sce4Json5Value7getTypeEv(&v) == 7);
    CHECK(_ZNK3sce4Json5Value5countEv(&v) == 11);
    CHECK(Text(_ZNK3sce4Json5Value9getStringEv(_ZNK3sce4Json5ValueixEPKc(&v, "name"))) == "Silent Hill");
    CHECK(Text(_ZNK3sce4Json5Value9getStringEv(_ZNK3sce4Json5ValueixEPKc(&v, "id"))) == "PPSA10112");
    const void* n = _ZNK3sce4Json5ValueixEPKc(&v, "n");
    CHECK(_ZNK3sce4Json5Value7getTypeEv(n) == 2 && *_ZNK3sce4Json5Value10getIntegerEv(n) == -42);
    CHECK(*_ZNK3sce4Json5Value11getUIntegerEv(n) == 0);  // negative is not representable as unsigned
    CHECK(*_ZNK3sce4Json5Value7getRealEv(n) == -42.0);
    const void* big = _ZNK3sce4Json5ValueixEPKc(&v, "big");
    CHECK(_ZNK3sce4Json5Value7getTypeEv(big) == 3 && *_ZNK3sce4Json5Value11getUIntegerEv(big) == UINT64_MAX);
    CHECK(*_ZNK3sce4Json5Value10getIntegerEv(big) == 0);
    CHECK(*_ZNK3sce4Json5Value7getRealEv(_ZNK3sce4Json5ValueixEPKc(&v, "pi")) == 3.25);
    CHECK(_ZNK3sce4Json5Value7getTypeEv(_ZNK3sce4Json5ValueixEPKc(&v, "exp")) == 4);
    CHECK(*_ZNK3sce4Json5Value10getBooleanEv(_ZNK3sce4Json5ValueixEPKc(&v, "ok")));
    CHECK(!*_ZNK3sce4Json5Value10getBooleanEv(_ZNK3sce4Json5ValueixEPKc(&v, "no")));
    CHECK(_ZNK3sce4Json5Value7getTypeEv(_ZNK3sce4Json5ValueixEPKc(&v, "nil")) == 0);
    const void* list = _ZNK3sce4Json5ValueixEPKc(&v, "list");
    CHECK(_ZNK3sce4Json5Value5countEv(list) == 4);
    CHECK(Text(_ZNK3sce4Json5Value9getStringEv(_ZNK3sce4Json5ValueixEm(list, 1))) == "two");
    CHECK(Text(_ZNK3sce4Json5Value9getStringEv(_ZNK3sce4Json5ValueixEPKc(_ZNK3sce4Json5ValueixEm(list, 3), "k"))) == "v");
    CHECK(Text(_ZNK3sce4Json5Value9getStringEv(_ZNK3sce4Json5ValueixEPKc(&v, "esc"))) == "a\"b\\c/d\n\xC3\xA9\xF0\x9F\x98\x80");
    // Misses and type mismatches return static defaults.
    CHECK(_ZNK3sce4Json5Value7getTypeEv(_ZNK3sce4Json5ValueixEPKc(&v, "missing")) == 0);
    CHECK(_ZNK3sce4Json5Value7getTypeEv(_ZNK3sce4Json5ValueixEm(list, 99)) == 0);
    CHECK(Text(_ZNK3sce4Json5Value9getStringEv(n)) == "");
    _ZN3sce4Json5ValueD1Ev(&v);
}

TEST(json_parse_errors_leave_value) {
    Library lib;
    ValueBuf v;
    _ZN3sce4Json5ValueC1El(&v, 7);
    const char* bad[] = {"", "   ", "{", "[1,]", "{\"a\":1,}", "{\"a\" 1}", "01", "1.", "-", "1e", "tru", "nul",
                         "\"abc", "\"\\x\"", "\"\\ud800\"", "\"\\udc00\"", "\"a\tb\"", "[1] 2", "{'a':1}",
                         "+1", "NaN", "[\"\\u12\"]"};
    for (const char* text : bad) {
        CHECK(Parse(&v, text) == kInvalidChar);
        CHECK(_ZNK3sce4Json5Value7getTypeEv(&v) == 2 && *_ZNK3sce4Json5Value10getIntegerEv(&v) == 7);
    }
    CHECK(Parse(&v, "1e999") == kSpecialFloat);
    CHECK(_ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm(&v, nullptr, 4) == kInvalidArgument);
    // Depth limit: 512 nested arrays parse, 513 do not.
    std::string deep(512, '['), close(512, ']');
    CHECK(Parse(&v, (deep + close).c_str()) == 0);
    CHECK(Parse(&v, ("[" + deep + close + "]").c_str()) == kInvalidChar);
    _ZN3sce4Json5ValueD1Ev(&v);
}

TEST(json_parse_size_and_nul) {
    Library lib;
    ValueBuf v;
    _ZN3sce4Json5ValueC1Ev(&v);
    const char text[] = {'[', '1', ',', '2', ']', 'x', 'x'};  // no NUL: size bounds the input
    CHECK(_ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm(&v, text, 5) == 0);
    CHECK(_ZNK3sce4Json5Value5countEv(&v) == 2);
    CHECK(_ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm(&v, text, 7) == kInvalidChar);
    const char nul[] = "{\"a\":1}\0garbage";  // a NUL inside the size ends the document
    CHECK(_ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm(&v, nul, sizeof(nul)) == 0);
    CHECK(*_ZNK3sce4Json5Value10getIntegerEv(_ZNK3sce4Json5ValueixEPKc(&v, "a")) == 1);
    _ZN3sce4Json5ValueD1Ev(&v);
}

TEST(json_serialize_roundtrip) {
    Library lib;
    ValueBuf v;
    _ZN3sce4Json5ValueC1Ev(&v);
    const char* doc = "{ \"b\" : [ true , null , -9223372036854775808 , 18446744073709551615 , 0.1 , 2.5e-8 , 1E2 ],"
                      " \"a\" : \"q\\\"\\\\\\u0001\\t/\xC3\xA9\" , \"e\":{}, \"z\":[] }";
    CHECK(Parse(&v, doc) == 0);
    const std::string expected =
        "{\"b\":[true,null,-9223372036854775808,18446744073709551615,0.1,2.5e-08,100.0],"
        "\"a\":\"q\\\"\\\\\\u0001\\t/\xC3\xA9\",\"e\":{},\"z\":[]}";
    CHECK(Serialize(&v) == expected);
    // serialize -> parse -> serialize is a fixed point.
    ValueBuf w;
    _ZN3sce4Json5ValueC1Ev(&w);
    CHECK(Parse(&w, expected.c_str()) == 0);
    CHECK(Serialize(&w) == expected);
    // toString: a string value yields its text, anything else its JSON.
    Ptr s;
    _ZN3sce4Json6StringC1Ev(&s);
    CHECK(_ZNK3sce4Json5Value8toStringERNS0_6StringE(_ZNK3sce4Json5ValueixEPKc(&v, "a"), &s) == 0);
    CHECK(Text(&s) == "q\"\\\x01\t/\xC3\xA9");
    CHECK(_ZNK3sce4Json5Value8toStringERNS0_6StringE(_ZNK3sce4Json5ValueixEPKc(&v, "e"), &s) == 0 && Text(&s) == "{}");
    // Non-finite reals cannot be written.
    CHECK(_ZN3sce4Json5Value3setEd(&w, std::nan("")) == 0);
    CHECK(_ZN3sce4Json5Value9serializeERNS0_6StringE(&w, &s) == kSpecialFloat);
    CHECK(Text(&s) == "{}");  // untouched on error
    _ZN3sce4Json5Value3setEd(&w, 1.0 / 3.0);
    CHECK(Serialize(&w) == "0.3333333333333333");
    _ZN3sce4Json6StringD1Ev(&s);
    _ZN3sce4Json5ValueD1Ev(&w);
    _ZN3sce4Json5ValueD1Ev(&v);
}

TEST(json_object_and_value_assignment) {
    Library lib;
    // Build {"title":"SH","year":2024} through Object::operator[] and Value::operator=.
    Ptr object;
    _ZN3sce4Json6ObjectC1Ev(&object);
    Ptr key1, key2;
    _ZN3sce4Json6StringC1EPKc(&key1, "title");
    _ZN3sce4Json6StringC1EPKc(&key2, "year");
    ValueBuf title, year;
    _ZN3sce4Json5ValueC1ERKNS0_6StringE(&title, &key1);  // a string value from a String ("title")
    _ZN3sce4Json5ValueC1El(&year, 2024);
    _ZN3sce4Json5ValueaSERKS1_(_ZN3sce4Json6ObjectixERKNS0_6StringE(&object, &key1), &title);
    _ZN3sce4Json5ValueaSERKS1_(_ZN3sce4Json6ObjectixERKNS0_6StringE(&object, &key2), &year);
    CHECK(_ZN3sce4Json6ObjectixERKNS0_6StringE(&object, &key1) == _ZN3sce4Json6ObjectixERKNS0_6StringE(&object, &key1));
    CHECK(_ZNK3sce4Json6Object4sizeEv(&object) == 2);
    // Deep copies: the copied object and a value built from it are independent of the original.
    Ptr copy;
    _ZN3sce4Json6ObjectC1ERKS1_(&copy, &object);
    ValueBuf doc;
    _ZN3sce4Json5ValueC1ERKNS0_6ObjectE(&doc, &copy);
    _ZN3sce4Json5Value3setEl(_ZN3sce4Json6ObjectixERKNS0_6StringE(&object, &key2), 1999);
    CHECK(Serialize(&doc) == "{\"title\":\"title\",\"year\":2024}");
    // Assigning a child to its own parent replaces the parent with the child's copy.
    ValueBuf parsed;
    _ZN3sce4Json5ValueC1Ev(&parsed);
    CHECK(Parse(&parsed, "{\"inner\":{\"x\":[1,2]}}") == 0);
    _ZN3sce4Json5ValueaSERKS1_(&parsed, _ZNK3sce4Json5ValueixEPKc(&parsed, "inner"));
    CHECK(Serialize(&parsed) == "{\"x\":[1,2]}");
    _ZN3sce4Json5ValueaSERKS1_(&parsed, &parsed);  // self-assignment is a no-op
    CHECK(Serialize(&parsed) == "{\"x\":[1,2]}");
    // Copy constructor and arrays.
    ValueBuf clone;
    _ZN3sce4Json5ValueC1ERKS1_(&clone, &parsed);
    Ptr array;
    _ZN3sce4Json5ArrayC1Ev(&array);
    _ZN3sce4Json5Array9push_backERKNS0_5ValueE(&array, &clone);
    _ZN3sce4Json5Array9push_backERKNS0_5ValueE(&array, &year);
    ValueBuf arr;
    _ZN3sce4Json5ValueC1ERKNS0_5ArrayE(&arr, &array);
    CHECK(Serialize(&arr) == "[{\"x\":[1,2]},2024]");
    // referObject turns a null value into an empty object.
    ValueBuf empty;
    _ZN3sce4Json5ValueC1Ev(&empty);
    CHECK(_ZN3sce4Json5Value11referObjectEv(&empty) != nullptr && Serialize(&empty) == "{}");
    ValueBuf text;
    _ZN3sce4Json5ValueC1EPKc(&text, "plain");
    CHECK(_ZN3sce4Json5Value11referObjectEv(&text) == nullptr);
    for (void* value : {static_cast<void*>(&title), static_cast<void*>(&year), static_cast<void*>(&doc), static_cast<void*>(&parsed),
                        static_cast<void*>(&clone), static_cast<void*>(&arr), static_cast<void*>(&empty), static_cast<void*>(&text)})
        _ZN3sce4Json5ValueD1Ev(value);
    _ZN3sce4Json5ArrayD1Ev(&array);
    _ZN3sce4Json6ObjectD1Ev(&copy);
    _ZN3sce4Json6ObjectD1Ev(&object);
    CHECK(_ZNK3sce4Json6String6lengthEv(&key1) == 5);
    _ZN3sce4Json6StringD1Ev(&key1);
    _ZN3sce4Json6StringD1Ev(&key2);
}
