// libSceNetCtl offline answers and SCE error codes.
#include "minitest.hpp"

#include <cstdint>
#include <cstring>

extern "C" void NetCtlTerm_nid_postfix();
extern "C" int NetCtlGetNatInfo_nid_postfix(void*);
extern "C" int NetCtlCheckCallback_nid_postfix();
extern "C" int NetCtlGetState_nid_postfix(int*);
extern "C" int NetCtlRegisterCallback(void*, void*, int*);
extern "C" int NetCtlUnregisterCallback(int);
extern "C" int NetCtlGetInfo_nid_postfix(int, void*);

namespace {
constexpr int kCallbackMax = static_cast<int>(0x80412103);
constexpr int kIdNotFound = static_cast<int>(0x80412104);
constexpr int kInvalidId = static_cast<int>(0x80412105);
constexpr int kInvalidCode = static_cast<int>(0x80412106);
constexpr int kInvalidAddr = static_cast<int>(0x80412107);
constexpr int kNotConnected = static_cast<int>(0x80412108);
}  // namespace

TEST(netctl_offline_state_and_nat) {
    int state = -1;
    CHECK(NetCtlGetState_nid_postfix(nullptr) == kInvalidAddr);
    CHECK(NetCtlGetState_nid_postfix(&state) == 0 && state == 0);
    std::uint8_t nat[16]{};
    CHECK(NetCtlGetNatInfo_nid_postfix(nullptr) == kInvalidAddr);
    CHECK(NetCtlGetNatInfo_nid_postfix(nat) == kNotConnected);
    CHECK(NetCtlCheckCallback_nid_postfix() == 0);
}

TEST(netctl_get_info_per_code) {
    std::uint8_t info[256];
    CHECK(NetCtlGetInfo_nid_postfix(1, nullptr) == kInvalidAddr);
    CHECK(NetCtlGetInfo_nid_postfix(0, info) == kInvalidCode);
    CHECK(NetCtlGetInfo_nid_postfix(22, info) == kInvalidCode);
    CHECK(NetCtlGetInfo_nid_postfix(-1, info) == kInvalidCode);
    std::uint32_t word = 0;
    std::memset(info, 0xAA, sizeof(info));
    CHECK(NetCtlGetInfo_nid_postfix(1, info) == 0);  // device: wired
    std::memcpy(&word, info, 4);
    CHECK(word == 0 && info[255] == 0);  // the whole union is written
    CHECK(NetCtlGetInfo_nid_postfix(2, info) == 0);  // ether address: locally administered unicast
    const std::uint8_t mac[6] = {0x02, 0, 0, 0, 0, 0x01};
    CHECK(std::memcmp(info, mac, 6) == 0 && (info[0] & 1) == 0 && (info[0] & 2) == 2);
    CHECK(NetCtlGetInfo_nid_postfix(3, info) == 0);
    std::memcpy(&word, info, 4);
    CHECK(word == 1500);
    std::memset(info, 0xAA, sizeof(info));
    CHECK(NetCtlGetInfo_nid_postfix(4, info) == 0);  // link: disconnected
    std::memcpy(&word, info, 4);
    CHECK(word == 0);
    for (int code = 5; code <= 21; ++code) {
        std::memset(info, 0xAA, sizeof(info));
        CHECK(NetCtlGetInfo_nid_postfix(code, info) == kNotConnected);
        CHECK(info[0] == 0xAA);  // untouched on error
    }
}

TEST(netctl_callback_slots) {
    NetCtlTerm_nid_postfix();
    int cid = -1;
    void* fn = reinterpret_cast<void*>(0x1000);
    CHECK(NetCtlRegisterCallback(nullptr, nullptr, &cid) == kInvalidAddr);
    CHECK(NetCtlRegisterCallback(fn, nullptr, nullptr) == kInvalidAddr);
    int cids[8];
    for (int i = 0; i < 8; ++i) {
        CHECK(NetCtlRegisterCallback(fn, nullptr, &cids[i]) == 0);
        CHECK(cids[i] == i);
    }
    CHECK(NetCtlRegisterCallback(fn, nullptr, &cid) == kCallbackMax);
    CHECK(NetCtlUnregisterCallback(-1) == kInvalidId);
    CHECK(NetCtlUnregisterCallback(8) == kInvalidId);
    CHECK(NetCtlUnregisterCallback(3) == 0);
    CHECK(NetCtlUnregisterCallback(3) == kIdNotFound);
    CHECK(NetCtlRegisterCallback(fn, nullptr, &cid) == 0 && cid == 3);
    CHECK(NetCtlCheckCallback_nid_postfix() == 0);  // no state transition offline: nothing is called
    NetCtlTerm_nid_postfix();
    CHECK(NetCtlUnregisterCallback(0) == kIdNotFound);
}
