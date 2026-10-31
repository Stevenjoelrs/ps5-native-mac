// libSceNet offline: loopback sockets, address helpers, epoll, resolver without DNS, SCE error codes.
#include "minitest.hpp"
#include "nid_pointer.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

extern "C" {
int* sceNetErrnoLoc_nid_postfix();
std::uint16_t sceNetHtons_nid_postfix(std::uint16_t);
int sceNetPoolCreate_nid_postfix(const char*, int, int);
int sceNetPoolDestroy_nid_postfix(int);
int sceNetInetPton_nid_postfix(int, const char*, void*);
const char* sceNetInetNtop_nid_postfix(int, const void*, char*, std::uint32_t);
int sceNetGetMacAddress_nid_postfix(std::uint8_t*, int);
int sceNetSocket_nid_postfix(const char*, int, int, int);
int sceNetSocketClose_nid_postfix(int);
int sceNetBind_nid_postfix(int, const void*, std::uint32_t);
int sceNetGetsockname_nid_postfix(int, void*, std::uint32_t*);
int sceNetSetsockopt_nid_postfix(int, int, int, const void*, std::uint32_t);
int sceNetSendto_nid_postfix(int, const void*, std::size_t, int, const void*, std::uint32_t);
int sceNetRecvfrom_nid_postfix(int, void*, std::size_t, int, void*, std::uint32_t*);
int sceNetGetSockInfo_nid_postfix(int, void*, int, int);
int sceNetEpollCreate_nid_postfix(const char*, int);
int sceNetEpollDestroy_nid_postfix(int);
int sceNetEpollControl_nid_postfix(int, int, int, const void*);
int sceNetEpollWait_nid_postfix(int, void*, int, int);
int sceNetResolverCreate_nid_postfix(const char*, int, int);
int sceNetResolverDestroy_nid_postfix(int);
int sceNetResolverStartNtoa_nid_postfix(int, const char*, std::uint32_t*, int, int, int);
int sceNetResolverStartNtoaMultipleRecords_nid_postfix(int, const char*, void*, int, int, int);
int sceNetResolverStartAton_nid_postfix(int, const std::uint32_t*, char*, int, int, int, int);
}

NID_POINTER(net_htons_nid, "iWQWrwiSt8A");

namespace {
constexpr int E(int errnum) { return static_cast<int>(0x80410100u | static_cast<unsigned>(errnum)); }
constexpr int kEnodns = static_cast<int>(0x804101E1u);
struct SockaddrIn {
    std::uint8_t len, family;
    std::uint16_t port;
    std::uint8_t addr[4];
    std::uint8_t zero[8];
};
struct EpollEvent {
    std::uint32_t events, reserved;
    std::uint64_t ident, data;
};
SockaddrIn Addr(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d, std::uint16_t portHost) {
    SockaddrIn in{};
    in.len = sizeof(in);
    in.family = 2;
    in.port = sceNetHtons_nid_postfix(portHost);
    in.addr[0] = a, in.addr[1] = b, in.addr[2] = c, in.addr[3] = d;
    return in;
}
int Errno() { return *sceNetErrnoLoc_nid_postfix(); }

// A UDP socket bound to the wildcard address on an ephemeral port; returns the port (network order).
int BoundUdp(const char* name, std::uint16_t& port) {
    const int s = sceNetSocket_nid_postfix(name, 2, 2, 0);
    CHECK(s >= 0);
    const SockaddrIn any = Addr(0, 0, 0, 0, 0);
    CHECK(sceNetBind_nid_postfix(s, &any, sizeof(any)) == 0);
    SockaddrIn local{};
    std::uint32_t length = sizeof(local);
    CHECK(sceNetGetsockname_nid_postfix(s, &local, &length) == 0 && length == sizeof(local));
    port = local.port;
    return s;
}
}  // namespace

TEST(net_address_helpers) {
    CHECK(sceNetHtons_nid_postfix(0x1234) == 0x3412);
    CHECK(Fn<std::uint16_t (*)(std::uint16_t)>(net_htons_nid)(0x00FF) == 0xFF00);
    std::uint8_t v4[4];
    CHECK(sceNetInetPton_nid_postfix(2, "192.168.0.254", v4) == 1);
    CHECK(v4[0] == 192 && v4[1] == 168 && v4[2] == 0 && v4[3] == 254);
    CHECK(sceNetInetPton_nid_postfix(2, "256.1.1.1", v4) == 0);
    CHECK(sceNetInetPton_nid_postfix(2, "1.2.3", v4) == 0);
    std::uint8_t v6[16];
    CHECK(sceNetInetPton_nid_postfix(28, "fe80::1", v6) == 1 && v6[0] == 0xfe && v6[1] == 0x80 && v6[15] == 1);
    CHECK(sceNetInetPton_nid_postfix(5, "1.2.3.4", v4) == E(47) && Errno() == 47);
    CHECK(sceNetInetPton_nid_postfix(2, nullptr, v4) == E(22) && Errno() == 22);
    char text[46];
    CHECK(sceNetInetNtop_nid_postfix(2, v4, text, sizeof(text)) == text && std::strcmp(text, "192.168.0.254") == 0);
    CHECK(sceNetInetNtop_nid_postfix(28, v6, text, sizeof(text)) == text && std::strcmp(text, "fe80::1") == 0);
    CHECK(sceNetInetNtop_nid_postfix(2, v4, text, 8) == nullptr && Errno() == 28);  // ENOSPC
    CHECK(sceNetInetNtop_nid_postfix(3, v4, text, sizeof(text)) == nullptr && Errno() == 47);
    std::uint8_t mac[6];
    CHECK(sceNetGetMacAddress_nid_postfix(mac, 0) == 0);
    const std::uint8_t expected[6] = {0x02, 0, 0, 0, 0, 0x01};  // same as libSceNetCtl ETHER_ADDR
    CHECK(std::memcmp(mac, expected, 6) == 0);
    CHECK(sceNetGetMacAddress_nid_postfix(nullptr, 0) == E(22));
    CHECK(sceNetGetMacAddress_nid_postfix(mac, 1) == E(22));
    const int pool = sceNetPoolCreate_nid_postfix("pool", 64 * 1024, 0);
    CHECK(pool > 0);
    CHECK(sceNetPoolCreate_nid_postfix("pool", 0, 0) == E(22));
    CHECK(sceNetPoolCreate_nid_postfix("pool", 4096, 1) == E(22));
    CHECK(sceNetPoolDestroy_nid_postfix(pool) == 0);
    CHECK(sceNetPoolDestroy_nid_postfix(pool) == E(9));
}

TEST(net_udp_loopback_offline) {
    CHECK(sceNetSocket_nid_postfix("bad", 1, 2, 0) == E(47));
    CHECK(sceNetSocket_nid_postfix("raw", 2, 3, 0) == E(43));
    std::uint16_t port = 0;
    const int rx = BoundUdp("rx", port);
    CHECK(port != 0);
    SockaddrIn local{};
    std::uint32_t length = sizeof(local);
    CHECK(sceNetGetsockname_nid_postfix(rx, &local, &length) == 0);
    CHECK(local.family == 2 && local.addr[0] == 0 && local.addr[3] == 0);  // the wildcard the guest bound
    const int tx = sceNetSocket_nid_postfix("tx", 2, 6 /* DGRAM_P2P */, 0);
    CHECK(tx >= 0);
    // Only loopback exists: other local addresses cannot be bound, other destinations are unreachable.
    const SockaddrIn lan = Addr(192, 168, 1, 5, 0);
    CHECK(sceNetBind_nid_postfix(tx, &lan, sizeof(lan)) == E(49) && Errno() == 49);
    const SockaddrIn remote = Addr(8, 8, 8, 8, 53);
    CHECK(sceNetSendto_nid_postfix(tx, "x", 1, 0, &remote, sizeof(remote)) == E(51) && Errno() == 51);
    const SockaddrIn broadcast = Addr(255, 255, 255, 255, 9);
    CHECK(sceNetSendto_nid_postfix(tx, "x", 1, 0, &broadcast, sizeof(broadcast)) == E(51));
    SockaddrIn to = Addr(127, 0, 0, 1, 0);
    to.port = port;
    CHECK(sceNetSendto_nid_postfix(tx, "hello", 5, 0, &to, sizeof(to)) == 5);
    // The implicit bind of the sender is the (reported) wildcard, backed by host loopback.
    SockaddrIn sender{};
    length = sizeof(sender);
    CHECK(sceNetGetsockname_nid_postfix(tx, &sender, &length) == 0 && sender.port != 0 && sender.addr[0] == 0);
    char buffer[16]{};
    SockaddrIn from{};
    std::uint32_t fromlen = sizeof(from);
    CHECK(sceNetRecvfrom_nid_postfix(rx, buffer, sizeof(buffer), 0, &from, &fromlen) == 5);
    CHECK(std::memcmp(buffer, "hello", 5) == 0 && from.addr[0] == 127 && from.addr[3] == 1 && fromlen == sizeof(from));
    CHECK(from.port == sender.port);
    CHECK(sceNetSendto_nid_postfix(tx, "x", 1, 0x1, &to, sizeof(to)) == E(45));  // unsupported flag
    CHECK(sceNetSendto_nid_postfix(999999, "x", 1, 0, &to, sizeof(to)) == E(9));
    CHECK(sceNetSocketClose_nid_postfix(tx) == 0);
    CHECK(sceNetSocketClose_nid_postfix(tx) == E(9));
    CHECK(sceNetSocketClose_nid_postfix(rx) == 0);
}

TEST(net_receive_timeouts_and_nbio) {
    std::uint16_t port = 0;
    const int s = BoundUdp("timeouts", port);
    char buffer[4];
    CHECK(sceNetRecvfrom_nid_postfix(s, buffer, sizeof(buffer), 0x80 /* DONTWAIT */, nullptr, nullptr) == E(35));
    const int timeoutUs = 30000;
    CHECK(sceNetSetsockopt_nid_postfix(s, 0xffff, 0x1106 /* SO_RCVTIMEO */, &timeoutUs, sizeof(timeoutUs)) == 0);
    const auto start = std::chrono::steady_clock::now();
    CHECK(sceNetRecvfrom_nid_postfix(s, buffer, sizeof(buffer), 0, nullptr, nullptr) == E(35) && Errno() == 35);
    CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(25));
    const int negative = -1;
    CHECK(sceNetSetsockopt_nid_postfix(s, 0xffff, 0x1106, &negative, sizeof(negative)) == E(22));
    const int on = 1;
    CHECK(sceNetSetsockopt_nid_postfix(s, 0xffff, 0x1200 /* SO_NBIO */, &on, sizeof(on)) == 0);
    CHECK(sceNetRecvfrom_nid_postfix(s, buffer, sizeof(buffer), 0, nullptr, nullptr) == E(35));
    CHECK(sceNetSetsockopt_nid_postfix(s, 0xffff, 0x4 /* SO_REUSEADDR */, &on, sizeof(on)) == 0);  // libkernel option
    CHECK(sceNetSetsockopt_nid_postfix(s, 6 /* IPPROTO_TCP */, 1, &on, sizeof(on)) == E(42));
    CHECK(sceNetSocketClose_nid_postfix(s) == 0);
}

TEST(net_epoll) {
    CHECK(sceNetEpollCreate_nid_postfix(nullptr, 0) == E(22));
    const int ep = sceNetEpollCreate_nid_postfix("ep", 0);
    CHECK(ep > 0);
    std::uint16_t port = 0;
    const int rx = BoundUdp("ep-rx", port);
    const int tx = sceNetSocket_nid_postfix("ep-tx", 2, 2, 0);
    EpollEvent want{0x1, 0, 0, 0xC0FFEEull};
    CHECK(sceNetEpollControl_nid_postfix(ep, 1, rx, &want) == 0);
    CHECK(sceNetEpollControl_nid_postfix(ep, 1, rx, &want) == E(17));  // EEXIST
    CHECK(sceNetEpollControl_nid_postfix(ep, 2, tx, &want) == E(2));   // MOD of an unregistered id
    CHECK(sceNetEpollControl_nid_postfix(ep, 1, 999999, &want) == E(9));
    CHECK(sceNetEpollControl_nid_postfix(ep, 4, rx, &want) == E(22));
    CHECK(sceNetEpollControl_nid_postfix(ep + 1000, 1, rx, &want) == E(9));
    EpollEvent got[4]{};
    CHECK(sceNetEpollWait_nid_postfix(ep, got, 4, 0) == 0);
    CHECK(sceNetEpollWait_nid_postfix(ep, got, 4, 10000) == 0);
    SockaddrIn to = Addr(127, 0, 0, 1, 0);
    to.port = port;
    CHECK(sceNetSendto_nid_postfix(tx, "ping", 4, 0, &to, sizeof(to)) == 4);
    CHECK(sceNetEpollWait_nid_postfix(ep, got, 4, -1) == 1);
    CHECK(got[0].events == 0x1 && got[0].ident == static_cast<std::uint64_t>(rx) && got[0].data == 0xC0FFEEull);
    CHECK(sceNetEpollWait_nid_postfix(ep, got, 0, 0) == E(22));
    CHECK(sceNetEpollControl_nid_postfix(ep, 3, rx, nullptr) == 0);
    CHECK(sceNetEpollControl_nid_postfix(ep, 3, rx, nullptr) == E(2));
    // A waiter on an empty epoll wakes when the epoll is destroyed.
    int waitResult = 0;
    std::thread waiter([&] { waitResult = sceNetEpollWait_nid_postfix(ep, got, 4, -1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(sceNetEpollDestroy_nid_postfix(ep) == 0);
    waiter.join();
    CHECK(waitResult == E(9));
    CHECK(sceNetEpollDestroy_nid_postfix(ep) == E(9));
    CHECK(sceNetSocketClose_nid_postfix(rx) == 0 && sceNetSocketClose_nid_postfix(tx) == 0);
}

TEST(net_resolver_without_dns) {
    CHECK(sceNetResolverCreate_nid_postfix(nullptr, 1, 0) == E(22));
    const int rid = sceNetResolverCreate_nid_postfix("resolver", 1, 0);
    CHECK(rid > 0);
    std::uint32_t address = 0;
    CHECK(sceNetResolverStartNtoa_nid_postfix(rid, "example.com", &address, 0, 0, 0) == kEnodns && Errno() == 0xE1);
    CHECK(sceNetResolverStartNtoa_nid_postfix(rid, "localhost", &address, 0, 0, 0) == kEnodns);
    CHECK(sceNetResolverStartNtoa_nid_postfix(rid, "10.1.2.3", &address, 0, 0, 0) == 0);
    const auto* b = reinterpret_cast<const std::uint8_t*>(&address);
    CHECK(b[0] == 10 && b[1] == 1 && b[2] == 2 && b[3] == 3);
    CHECK(sceNetResolverStartNtoa_nid_postfix(rid, "10.1.2.3", &address, 0, 0, 0x10000) == kEnodns);  // literals disabled
    CHECK(sceNetResolverStartNtoa_nid_postfix(rid, "10.1.2.3", &address, 0, 0, 0x4) == E(22));
    CHECK(sceNetResolverStartNtoa_nid_postfix(rid + 100, "10.1.2.3", &address, 0, 0, 0) == E(9));
    unsigned char info[384];
    std::memset(info, 0xAA, sizeof(info));
    CHECK(sceNetResolverStartNtoaMultipleRecords_nid_postfix(rid, "127.0.0.1", info, 0, 0, 0) == 0);
    std::int32_t records = 0, family = 0;
    std::memcpy(&records, info + 320, 4);
    std::memcpy(&family, info + 16, 4);
    CHECK(records == 1 && family == 2 && info[0] == 127 && info[3] == 1 && info[383] == 0);
    CHECK(sceNetResolverStartNtoaMultipleRecords_nid_postfix(rid, "psn.example", info, 0, 0, 0) == kEnodns);
    char name[64];
    CHECK(sceNetResolverStartAton_nid_postfix(rid, &address, name, sizeof(name), 0, 0, 0) == kEnodns);
    CHECK(sceNetResolverDestroy_nid_postfix(rid) == 0);
    CHECK(sceNetResolverDestroy_nid_postfix(rid) == E(9));
}

TEST(net_sock_info) {
    std::uint16_t port = 0;
    const int s = BoundUdp("info-socket", port);
    unsigned char info[2][160];
    std::memset(info, 0xEE, sizeof(info));
    CHECK(sceNetGetSockInfo_nid_postfix(s, info, 2, 0) == 1);
    CHECK(std::strcmp(reinterpret_cast<char*>(info[0]), "info-socket") == 0);
    std::int32_t id = -1, state = 0;
    std::uint16_t localPort = 0;
    std::memcpy(&id, info[0] + 36, 4);
    std::memcpy(&localPort, info[0] + 60, 2);
    std::memcpy(&state, info[0] + 68, 4);
    CHECK(id == s && info[0][40] == 2 && localPort == port && state == 2);
    CHECK(info[1][0] == 0xEE);  // only one entry written
    CHECK(sceNetGetSockInfo_nid_postfix(-1, info, 2, 0) >= 1);
    CHECK(sceNetGetSockInfo_nid_postfix(999999, info, 1, 0) == E(9));
    CHECK(sceNetGetSockInfo_nid_postfix(s, nullptr, 1, 0) == E(22));
    CHECK(sceNetSocketClose_nid_postfix(s) == 0);
}

// REVIEW_AGC_NET (TSan): epoll waiters race registrations, socket close and epoll destroy. Waiters must end with
// a count, 0 or EBADF (destroyed), never hang past their timeout or touch freed state.
TEST(net_epoll_concurrent_wait_control_destroy) {
    for (int round = 0; round < 3; ++round) {
        const int ep = sceNetEpollCreate_nid_postfix("stress", 0);
        REQUIRE(ep > 0);
        int socks[4];
        for (int& s : socks) {
            s = sceNetSocket_nid_postfix("s", 2, 2, 0);
            REQUIRE(s >= 0);
            const SockaddrIn any = Addr(0, 0, 0, 0, 0);
            CHECK(sceNetBind_nid_postfix(s, &any, sizeof(any)) == 0);
        }
        int results[3] = {0, 0, 0};
        std::thread waiters[3];
        for (int w = 0; w < 3; ++w)
            waiters[w] = std::thread([&, w] {
                EpollEvent ev[4];
                for (int i = 0; i < 20; ++i) {
                    const int r = sceNetEpollWait_nid_postfix(ep, ev, 4, 2000);
                    if (r == E(9)) { results[w] = 1; return; }  // destroyed
                    if (r < 0) { results[w] = -1; return; }
                }
                results[w] = 2;
            });
        std::thread control([&] {
            for (int i = 0; i < 40; ++i) {
                EpollEvent ev{0x2, 0, 0, static_cast<std::uint64_t>(i)};  // EPOLLOUT: ready at once
                const int s = socks[i % 4];
                const int r = sceNetEpollControl_nid_postfix(ep, 1, s, &ev);
                CHECK(r == 0 || r == E(17));
                const int d = sceNetEpollControl_nid_postfix(ep, 3, s, nullptr);
                CHECK(d == 0 || d == E(2));
            }
        });
        control.join();
        CHECK(sceNetSocketClose_nid_postfix(socks[0]) == 0);
        CHECK(sceNetEpollDestroy_nid_postfix(ep) == 0);
        for (auto& t : waiters) t.join();
        for (int r : results) CHECK(r == 1 || r == 2);
        for (int i = 1; i < 4; ++i) CHECK(sceNetSocketClose_nid_postfix(socks[i]) == 0);
    }
}
