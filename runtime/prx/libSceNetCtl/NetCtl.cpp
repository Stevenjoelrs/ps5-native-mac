// libSceNetCtl for an offline console (the native runtime has no PSN and gives the title no network).
//
// Reference: Kyty src/libs/network.cpp NetCtl (forced offline: state DISCONNECTED, error codes, callback
// slots) and AnyPS5 core/libs/prx/libSceNetCtl/Export.cpp (codes, GetNatInfo NOT_CONNECTED).
//
// GetInfo answers per info code the way a PS5 with no connection does:
//   1 DEVICE      wired (0)              3 MTU   1500
//   2 ETHER_ADDR  the console's MAC       4 LINK  disconnected (0)
//   5..21 (BSSID, SSID, WIFI_SECURITY, RSSI, CHANNEL, IP_CONFIG, DHCP_HOSTNAME, PPPOE_AUTH_NAME,
//          IP_ADDRESS, NETMASK, DEFAULT_ROUTE, PRIMARY/SECONDARY_DNS, HTTP_PROXY_*) describe a wireless
//          association or an IP configuration that does not exist: SCE_NET_CTL_ERROR_NOT_CONNECTED.
//   anything else: SCE_NET_CTL_ERROR_INVALID_CODE.
// The interface properties (1..4) exist without a connection; the hardware address is a fixed,
// locally administered unicast MAC (02:00:00:00:00:01) so nothing about the host leaks to the title.
//
// Callbacks are kept in Kyty's eight slots. They fire on connection-state transitions; the offline state
// never changes, so CheckCallback has no event to deliver.
#include "prx/libc/include/General.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace {

constexpr int SCE_NET_CTL_ERROR_CALLBACK_MAX = static_cast<int>(0x80412103);
constexpr int SCE_NET_CTL_ERROR_ID_NOT_FOUND = static_cast<int>(0x80412104);
constexpr int SCE_NET_CTL_ERROR_INVALID_ID = static_cast<int>(0x80412105);
constexpr int SCE_NET_CTL_ERROR_INVALID_CODE = static_cast<int>(0x80412106);
constexpr int SCE_NET_CTL_ERROR_INVALID_ADDR = static_cast<int>(0x80412107);
constexpr int SCE_NET_CTL_ERROR_NOT_CONNECTED = static_cast<int>(0x80412108);

constexpr int NET_CTL_STATE_DISCONNECTED = 0;
constexpr int NET_CTL_INFO_DEVICE = 1;
constexpr int NET_CTL_INFO_ETHER_ADDR = 2;
constexpr int NET_CTL_INFO_MTU = 3;
constexpr int NET_CTL_INFO_LINK = 4;
constexpr int NET_CTL_INFO_HTTP_PROXY_PORT = 21;
constexpr std::uint32_t NET_CTL_DEVICE_WIRED = 0;
constexpr std::uint32_t NET_CTL_LINK_DISCONNECTED = 0;
constexpr std::uint32_t kEthernetMtu = 1500;
constexpr std::uint8_t kEtherAddr[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
constexpr int kCallbacksMax = 8;

// SceNetCtlInfo (Kyty NetCtlInfo): a union whose largest members are the 256-byte dhcp_hostname and
// http_proxy_server strings.
union NetCtlInfo {
    std::uint32_t device;
    std::uint8_t ether_addr[6];
    std::uint32_t mtu;
    std::uint32_t link;
    char dhcp_hostname[256];
    char http_proxy_server[256];
};
static_assert(sizeof(NetCtlInfo) == 256);

struct CallbackSlot {
    void* func = nullptr;  // guest address of void (*)(int event, void* arg)
    void* arg = nullptr;
};

std::mutex g_mutex;
std::array<CallbackSlot, kCallbacksMax> g_callbacks;

}  // namespace

extern "C" {

void APS5_VABI NetCtlTerm_nid_postfix() {
    std::lock_guard lock(g_mutex);
    g_callbacks.fill({});
}

int APS5_VABI NetCtlGetNatInfo_nid_postfix(void* nat_info) {
    if (nat_info == nullptr) return SCE_NET_CTL_ERROR_INVALID_ADDR;
    return SCE_NET_CTL_ERROR_NOT_CONNECTED;  // NAT type needs a STUN exchange over a connection
}

int APS5_VABI NetCtlCheckCallback_nid_postfix() { return 0; }

int APS5_VABI NetCtlGetState_nid_postfix(int* state) {
    if (state == nullptr) return SCE_NET_CTL_ERROR_INVALID_ADDR;
    *state = NET_CTL_STATE_DISCONNECTED;
    return 0;
}

int APS5_VABI NetCtlRegisterCallback(void* callback, void* arg, int* cid) {
    if (callback == nullptr || cid == nullptr) return SCE_NET_CTL_ERROR_INVALID_ADDR;
    std::lock_guard lock(g_mutex);
    for (int i = 0; i < kCallbacksMax; ++i) {
        auto& slot = g_callbacks[static_cast<std::size_t>(i)];
        if (slot.func != nullptr) continue;
        slot = {callback, arg};
        *cid = i;
        return 0;
    }
    return SCE_NET_CTL_ERROR_CALLBACK_MAX;
}

int APS5_VABI NetCtlUnregisterCallback(int cid) {
    if (cid < 0 || cid >= kCallbacksMax) return SCE_NET_CTL_ERROR_INVALID_ID;
    std::lock_guard lock(g_mutex);
    auto& slot = g_callbacks[static_cast<std::size_t>(cid)];
    if (slot.func == nullptr) return SCE_NET_CTL_ERROR_ID_NOT_FOUND;
    slot = {};
    return 0;
}

int APS5_VABI NetCtlGetInfo_nid_postfix(int code, void* info) {
    if (info == nullptr) return SCE_NET_CTL_ERROR_INVALID_ADDR;
    if (code < NET_CTL_INFO_DEVICE || code > NET_CTL_INFO_HTTP_PROXY_PORT) return SCE_NET_CTL_ERROR_INVALID_CODE;
    if (code > NET_CTL_INFO_LINK) return SCE_NET_CTL_ERROR_NOT_CONNECTED;
    NetCtlInfo value;
    std::memset(&value, 0, sizeof(value));
    switch (code) {
        case NET_CTL_INFO_DEVICE: value.device = NET_CTL_DEVICE_WIRED; break;
        case NET_CTL_INFO_ETHER_ADDR: std::memcpy(value.ether_addr, kEtherAddr, sizeof(kEtherAddr)); break;
        case NET_CTL_INFO_MTU: value.mtu = kEthernetMtu; break;
        case NET_CTL_INFO_LINK: value.link = NET_CTL_LINK_DISCONNECTED; break;
        default: break;
    }
    std::memcpy(info, &value, sizeof(value));
    return 0;
}

}  // extern "C"

APS5_EXPORT("Z4wwCFiBELQ", NetCtlTerm_nid_postfix);
APS5_EXPORT("JO4yuTuMoKI", NetCtlGetNatInfo_nid_postfix);
APS5_EXPORT("iQw3iQPhvUQ", NetCtlCheckCallback_nid_postfix);
APS5_EXPORT("uBPlr0lbuiI", NetCtlGetState_nid_postfix);
APS5_EXPORT("UJ+Z7Q+4ck0", NetCtlRegisterCallback);
APS5_EXPORT("Rqm2OnZMCz0", NetCtlUnregisterCallback);
APS5_EXPORT("obuxdTiwkF8", NetCtlGetInfo_nid_postfix);
