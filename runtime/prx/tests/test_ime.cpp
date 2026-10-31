// libSceIme hardware-keyboard state on a host with no PS5 keyboard (prx/libSceIme/Ime.cpp).
#include <cstdint>
#include <cstring>

#include "minitest.hpp"
#include "nid_pointer.hpp"

NID_POINTER(g_nidKbOpen, "eaFXjfJv3xs");
NID_POINTER(g_nidKbClose, "PMVehSlfZ94");
NID_POINTER(g_nidKbGetInfo, "VkqLPArfFdc");
NID_POINTER(g_nidKbGetResourceId, "dKadqZFgKKQ");
NID_POINTER(g_nidUpdate, "-4GCfYdNF1s");

namespace {

constexpr int kErrBusy = static_cast<int>(0x80bc0001u);
constexpr int kErrNotOpened = static_cast<int>(0x80bc0002u);
constexpr int kErrConnectionFailed = static_cast<int>(0x80bc0004u);
constexpr int kErrInvalidUserId = static_cast<int>(0x80bc0010u);
constexpr int kErrInvalidHandler = static_cast<int>(0x80bc0022u);
constexpr int kErrNoResourceId = static_cast<int>(0x80bc0023u);
constexpr int kErrInvalidAddress = static_cast<int>(0x80bc0031u);

struct KeyboardParam {
    std::uint32_t option, reserved1;
    void* arg;
    void* handler;
    std::uint64_t reserved2[2];
};
struct ResourceIds {
    std::int32_t userId;
    std::uint32_t resourceId[5];
};

void Handler(void*, const void*) {}

using KbOpen = int (*)(std::int32_t, const KeyboardParam*);
using KbClose = int (*)(std::int32_t);
using KbGetInfo = int (*)(std::uint32_t, void*);
using KbGetResourceId = int (*)(std::int32_t, ResourceIds*);
using Update = int (*)(void*);

}  // namespace

TEST(ime_keyboard_open_close_without_a_device) {
    KeyboardParam param{};
    param.handler = reinterpret_cast<void*>(&Handler);
    const std::int32_t user = 0x10000001;
    unsigned char info[64];
    CHECK(Fn<KbGetInfo>(g_nidKbGetInfo)(1, info) == kErrNotOpened);
    CHECK(Fn<KbOpen>(g_nidKbOpen)(user, &param) == 0);
    CHECK(Fn<KbOpen>(g_nidKbOpen)(user, &param) == kErrBusy);
    ResourceIds ids;
    std::memset(&ids, 0xff, sizeof(ids));
    CHECK(Fn<KbGetResourceId>(g_nidKbGetResourceId)(user, &ids) == kErrConnectionFailed);
    CHECK(ids.userId == user);
    for (auto id : ids.resourceId) CHECK(id == 0);
    CHECK(Fn<KbGetInfo>(g_nidKbGetInfo)(1, info) == kErrNoResourceId);
    CHECK(Fn<Update>(g_nidUpdate)(reinterpret_cast<void*>(&Handler)) == 0);
    CHECK(Fn<KbClose>(g_nidKbClose)(user) == 0);
    CHECK(Fn<KbClose>(g_nidKbClose)(user) == kErrNotOpened);
    CHECK(Fn<KbGetResourceId>(g_nidKbGetResourceId)(user, &ids) == kErrNotOpened);
}

TEST(ime_keyboard_argument_checks) {
    KeyboardParam param{};
    CHECK(Fn<KbOpen>(g_nidKbOpen)(0x10000001, nullptr) == kErrInvalidAddress);
    CHECK(Fn<KbOpen>(g_nidKbOpen)(0x10000001, &param) == kErrInvalidHandler);
    param.handler = reinterpret_cast<void*>(&Handler);
    CHECK(Fn<KbOpen>(g_nidKbOpen)(-1, &param) == kErrInvalidUserId);
    CHECK(Fn<KbClose>(g_nidKbClose)(-1) == kErrInvalidUserId);
    CHECK(Fn<KbGetResourceId>(g_nidKbGetResourceId)(0x10000001, nullptr) == kErrInvalidAddress);
    ResourceIds ids{};
    CHECK(Fn<KbGetResourceId>(g_nidKbGetResourceId)(-1, &ids) == kErrInvalidUserId);
    CHECK(Fn<KbGetInfo>(g_nidKbGetInfo)(1, nullptr) == kErrInvalidAddress);
    CHECK(Fn<Update>(g_nidUpdate)(nullptr) == kErrInvalidHandler);
}
