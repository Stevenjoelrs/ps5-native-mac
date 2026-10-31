// libSceNet on an offline console: real local sockets and address helpers, no connectivity.
//
// References: AnyPS5 core/libs/prx/libSceNet/Export.cpp (signatures, errno convention), Kyty src/libs/network.cpp
// (resolver/epoll argument checks), SharpProspero Interop/Net/Socket.cs (SDK constants and SceNetSockInfo /
// SceNetEpollEvent layouts), PS4 error table (psdevwiki "Error Codes": SCE_NET_ERROR_* = 0x80410100 | errno,
// SCE_NET_ERROR_EEXIST "EPOLL_CTL_ADD to an already associated id", SCE_NET_ERROR_RESOLVER_ENODNS 0x804101E1).
//
// Model of the console this runtime presents (NetCtl reports a wired interface with no link and no IP):
//  * Sockets are the guest's kernel sockets (libkernel Socket layer, host-backed), so an id from sceNetSocket is
//    also a libkernel descriptor, as on the PS5. libSceNet keeps per-socket metadata on top: the debug name, the
//    SCE type (P2P types included), SO_NBIO, SCE_NET_SO_SNDTIMEO/RCVTIMEO (microseconds) and whether the guest
//    bound the wildcard address.
//  * Only loopback exists. A wildcard bind binds the loopback address on the host (no host LAN exposure) and
//    getsockname reports the wildcard back; binding any other address is EADDRNOTAVAIL. Sending to a
//    non-loopback destination is ENETUNREACH (no route), as on a console without an IP configuration.
//  * The resolver has no DNS server: name lookups and reverse lookups fail with SCE_NET_ERROR_RESOLVER_ENODNS;
//    a dotted-quad IPv4 literal resolves locally (unless SCE_NET_RESOLVER_START_NTOA_DISABLE_IPADDRESS).
//  * Every failure returns SCE_NET_ERROR_* (0x80410100 | errno) and stores errno in the per-thread
//    sceNetErrnoLoc() slot.
//  * Epoll ids are libSceNet objects; waits poll the registered sockets through the libkernel poll and wake
//    when the epoll is destroyed. Timeouts are in microseconds (-1 = forever).
//  * The MAC address is the same locally administered 02:00:00:00:00:01 libSceNetCtl reports.
//
// Socket options beyond the libkernel SOL_SOCKET set (REUSEADDR, KEEPALIVE, DONTROUTE, BROADCAST, OOBINLINE,
// LINGER, SNDBUF, RCVBUF) plus SO_NBIO and the SCE send/receive timeouts are refused with ENOPROTOOPT by the
// libkernel socket layer (item P-NET-SOCKOPT).
#include "prx/libc/include/General.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
int* APS5_VABI __error_nid_postfix();
int APS5_VABI socket_nid_postfix(int family, int type, int protocol);
int APS5_VABI bind_nid_postfix(int descriptor, const void* address, std::uint32_t length);
int APS5_VABI getsockname_nid_postfix(int descriptor, void* address, std::uint32_t* length);
int APS5_VABI setsockopt_nid_postfix(int descriptor, int level, int option, const void* value, std::uint32_t length);
int APS5_VABI fcntl_nid_postfix(int descriptor, int command, std::intptr_t argument = 0);
std::int64_t APS5_VABI sendto_nid_postfix(int descriptor, const void* buffer, std::uint64_t length, int flags, const void* address,
                                          std::uint32_t addressLength);
std::int64_t APS5_VABI recvfrom_nid_postfix(int descriptor, void* buffer, std::uint64_t length, int flags, void* address,
                                            std::uint32_t* addressLength);
int APS5_VABI close_nid_postfix(int descriptor);
int APS5_VABI poll_nid_postfix(void* descriptors, std::uint32_t count, int timeout);
int APS5_VABI __inet_pton_nid_postfix(int family, const char* text, void* destination);
const char* APS5_VABI __inet_ntop_nid_postfix(int family, const void* source, char* destination, std::uint32_t capacity);
}

namespace {

constexpr int kErrorBase = static_cast<int>(0x80410100u);
constexpr int NET_ENOENT = 2;
constexpr int NET_EBADF = 9;
constexpr int NET_EFAULT = 14;
constexpr int NET_EEXIST = 17;
constexpr int NET_EINVAL = 22;
constexpr int NET_EAGAIN = 35;
constexpr int NET_EAFNOSUPPORT = 47;
constexpr int NET_EADDRNOTAVAIL = 49;
constexpr int NET_ENETUNREACH = 51;
constexpr int NET_EPROTONOSUPPORT = 43;
constexpr int NET_EOPNOTSUPP = 45;
constexpr int NET_RESOLVER_ENODNS = 0xE1;  // SCE_NET_ERROR_RESOLVER_ENODNS = 0x804101E1

constexpr int AF_INET_SCE = 2;
constexpr int AF_INET6_SCE = 28;
constexpr int SOCK_STREAM_SCE = 1;
constexpr int SOCK_DGRAM_SCE = 2;
constexpr int SOCK_RAW_SCE = 3;
constexpr int SOCK_DGRAM_P2P = 6;
constexpr int SOCK_STREAM_P2P = 10;
constexpr int SOL_SOCKET_SCE = 0xFFFF;
constexpr int SO_SNDTIMEO_SCE = 0x1105;
constexpr int SO_RCVTIMEO_SCE = 0x1106;
constexpr int SO_SNDTIMEO_BSD = 0x1005;
constexpr int SO_RCVTIMEO_BSD = 0x1006;
constexpr int SO_NBIO = 0x1200;
constexpr int MSG_PEEK_SCE = 0x2;
constexpr int MSG_DONTWAIT_SCE = 0x80;
constexpr int kKernelNoSignal = 0x20000;
constexpr int kKernelFGetFl = 3;
constexpr int kKernelFSetFl = 4;
constexpr int kKernelONonblock = 4;
constexpr std::uint32_t EPOLLIN_SCE = 0x1;
constexpr std::uint32_t EPOLLOUT_SCE = 0x2;
constexpr std::uint32_t EPOLLERR_SCE = 0x8;
constexpr std::uint32_t EPOLLHUP_SCE = 0x10;
constexpr int EPOLL_CTL_ADD_SCE = 1;
constexpr int EPOLL_CTL_MOD_SCE = 2;
constexpr int EPOLL_CTL_DEL_SCE = 3;
constexpr int RESOLVER_ASYNC = 0x1;
constexpr int RESOLVER_START_NTOA_DISABLE_IPADDRESS = 0x10000;
constexpr int SOCKINFO_STATE_OPENED = 2;
constexpr int SOCKINFO_F_SELF = 0x1;
constexpr int SOCKINFO_F_NONBLOCK = 0x00200000;
constexpr int SOCKINFO_F_IPV6 = 0x00400000;
constexpr std::uint8_t kEtherAddr[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};

struct SockaddrIn {  // SceNetSockaddrIn
    std::uint8_t len;
    std::uint8_t family;
    std::uint16_t port;
    std::uint32_t addr;
    std::uint8_t zero[8];
};
static_assert(sizeof(SockaddrIn) == 16);
struct SockaddrIn6 {  // SceNetSockaddrIn6
    std::uint8_t len;
    std::uint8_t family;
    std::uint16_t port;
    std::uint32_t flowinfo;
    std::uint8_t addr[16];
    std::uint32_t scope;
};
static_assert(sizeof(SockaddrIn6) == 28);

struct EpollEvent {  // SceNetEpollEvent
    std::uint32_t events;
    std::uint32_t reserved;
    std::uint64_t ident;
    std::uint64_t data;
};
static_assert(sizeof(EpollEvent) == 24);

struct SockInfo {  // SceNetSockInfo (SharpProspero Socket.cs)
    char name[32];
    std::int32_t pid;
    std::int32_t s;
    std::int8_t socketType;
    std::int8_t policy;
    std::int8_t priority;
    std::int8_t reserved8;
    std::int32_t recvQueueLength;
    std::int32_t sendQueueLength;
    std::uint32_t localAdr;
    std::uint32_t remoteAdr;
    std::uint16_t localPort;
    std::uint16_t remotePort;
    std::uint16_t localVPort;
    std::uint16_t remoteVPort;
    std::int32_t state;
    std::int32_t flags;
    std::int32_t txBps, rxBps, maxTxBps, maxRxBps, txVBps, rxVBps;
    std::int32_t recvBufferSize;
    std::int32_t sendBufferSize;
    std::int32_t reserved6[8];
    std::int32_t txDrops;
    std::int32_t rxDrops;
    std::int32_t txWait;
    std::int32_t reserved[2];
};
static_assert(sizeof(SockInfo) == 160 && offsetof(SockInfo, state) == 68 && offsetof(SockInfo, txDrops) == 140);

struct ResolverAddr {  // SceNetResolverAddr
    std::uint8_t addr[16];  // SceNetInAddr / SceNetIn6Addr union
    std::int32_t af;
    std::int32_t reserved[3];
};
struct ResolverInfo {  // SceNetResolverInfo
    ResolverAddr addrs[10];
    std::int32_t records;
    std::int32_t dns4records;
    std::int32_t reserved1;
    std::int32_t reserved[13];
};
static_assert(sizeof(ResolverAddr) == 32 && sizeof(ResolverInfo) == 384 && offsetof(ResolverInfo, records) == 320);

struct KernelPoll {  // libkernel struct pollfd
    int descriptor;
    short events;
    short revents;
};

struct SocketMeta {
    std::string name;
    int family = 0;
    int type = 0;  // SCE type as requested (P2P types kept)
    bool nonblocking = false;
    bool bound = false;
    bool wildcardBound = false;
    int sendTimeoutUs = 0;
    int recvTimeoutUs = 0;
};

struct Epoll {
    std::string name;
    std::map<int, EpollEvent> registrations;  // socket id -> event mask + user data
};

struct State {
    std::mutex mutex;
    std::condition_variable changed;
    std::map<int, SocketMeta> sockets;
    std::map<int, Epoll> epolls;
    std::map<int, std::size_t> pools;
    std::map<int, std::string> resolvers;
    int nextEpoll = 1;
    int nextPool = 1;
    int nextResolver = 1;
};

State& Net() {
    static State state;
    return state;
}

int& Errno() {
    thread_local int value = 0;
    return value;
}

int Fail(int error) {
    Errno() = error;
    return kErrorBase | error;
}

// A libkernel call failed (-1 with the guest errno set): report it the libSceNet way.
int FailFromKernel() { return Fail(*__error_nid_postfix()); }

bool IsLoopbackV4(std::uint32_t networkOrder) {
    const auto* b = reinterpret_cast<const std::uint8_t*>(&networkOrder);
    return b[0] == 127;
}
bool IsLoopbackV6(const std::uint8_t* a) {
    static constexpr std::uint8_t loop[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    return std::memcmp(a, loop, 16) == 0;
}
bool IsZero(const std::uint8_t* a, std::size_t n) {
    return std::all_of(a, a + n, [](std::uint8_t b) { return b == 0; });
}

// Waits until the socket is ready for `events` (libkernel poll); 0 ready, NET_EAGAIN on timeout.
int WaitReady(int s, short events, int timeoutUs) {
    KernelPoll entry{s, events, 0};
    const int timeoutMs = timeoutUs < 0 ? -1 : (timeoutUs + 999) / 1000;
    const int ready = poll_nid_postfix(&entry, 1, timeoutMs);
    if (ready < 0) return *__error_nid_postfix();
    return ready == 0 ? NET_EAGAIN : 0;
}

}  // namespace

extern "C" {

int* APS5_VABI sceNetErrnoLoc_nid_postfix() { return &Errno(); }

std::uint16_t APS5_VABI sceNetHtons_nid_postfix(std::uint16_t host16) {
    return static_cast<std::uint16_t>((host16 << 8) | (host16 >> 8));
}

// ---- memory pools -------------------------------------------------------------------------------------------

int APS5_VABI sceNetPoolCreate_nid_postfix(const char* name, int size, int flags) {
    (void)name;
    if (size <= 0 || flags != 0) return Fail(NET_EINVAL);
    auto& net = Net();
    std::lock_guard lock(net.mutex);
    const int id = net.nextPool++;
    net.pools.emplace(id, static_cast<std::size_t>(size));
    return id;
}

int APS5_VABI sceNetPoolDestroy_nid_postfix(int memid) {
    auto& net = Net();
    std::lock_guard lock(net.mutex);
    return net.pools.erase(memid) != 0 ? 0 : Fail(NET_EBADF);
}

// ---- address helpers ----------------------------------------------------------------------------------------

// 1 valid, 0 not an address of that family, negative SCE error otherwise.
int APS5_VABI sceNetInetPton_nid_postfix(int af, const char* src, void* dst) {
    if (src == nullptr || dst == nullptr) return Fail(NET_EINVAL);
    if (af != AF_INET_SCE && af != AF_INET6_SCE) return Fail(NET_EAFNOSUPPORT);
    const int result = __inet_pton_nid_postfix(af, src, dst);
    return result < 0 ? FailFromKernel() : result;
}

const char* APS5_VABI sceNetInetNtop_nid_postfix(int af, const void* src, char* dst, std::uint32_t size) {
    if (src == nullptr || dst == nullptr) {
        Fail(NET_EINVAL);
        return nullptr;
    }
    if (af != AF_INET_SCE && af != AF_INET6_SCE) {
        Fail(NET_EAFNOSUPPORT);
        return nullptr;
    }
    const char* result = __inet_ntop_nid_postfix(af, src, dst, size);
    if (result == nullptr) Fail(*__error_nid_postfix());
    return result;
}

int APS5_VABI sceNetGetMacAddress_nid_postfix(std::uint8_t* addr, int flags) {
    if (addr == nullptr || flags != 0) return Fail(NET_EINVAL);
    std::memcpy(addr, kEtherAddr, sizeof(kEtherAddr));
    return 0;
}

// ---- sockets ------------------------------------------------------------------------------------------------

int APS5_VABI sceNetSocket_nid_postfix(const char* name, int family, int type, int protocol) {
    if (family != AF_INET_SCE && family != AF_INET6_SCE) return Fail(NET_EAFNOSUPPORT);
    int kernelType;
    switch (type) {
        case SOCK_STREAM_SCE:
        case SOCK_STREAM_P2P: kernelType = SOCK_STREAM_SCE; break;
        case SOCK_DGRAM_SCE:
        case SOCK_DGRAM_P2P: kernelType = SOCK_DGRAM_SCE; break;
        case SOCK_RAW_SCE: return Fail(NET_EPROTONOSUPPORT);  // raw IP needs an interface address
        default: return Fail(NET_EPROTONOSUPPORT);
    }
    const int s = socket_nid_postfix(family, kernelType, protocol);
    if (s < 0) return FailFromKernel();
    SocketMeta meta;
    meta.name = name != nullptr ? std::string(name).substr(0, 31) : std::string();
    meta.family = family;
    meta.type = type;
    auto& net = Net();
    std::lock_guard lock(net.mutex);
    net.sockets[s] = std::move(meta);
    return s;
}

int APS5_VABI sceNetSocketClose_nid_postfix(int s) {
    auto& net = Net();
    {
        std::lock_guard lock(net.mutex);
        if (net.sockets.erase(s) == 0) return Fail(NET_EBADF);
        for (auto& [id, epoll] : net.epolls) epoll.registrations.erase(s);
    }
    net.changed.notify_all();
    return close_nid_postfix(s) == 0 ? 0 : FailFromKernel();
}

int APS5_VABI sceNetBind_nid_postfix(int s, const void* addr, std::uint32_t addrlen) {
    int family;
    {
        auto& net = Net();
        std::lock_guard lock(net.mutex);
        const auto it = net.sockets.find(s);
        if (it == net.sockets.end()) return Fail(NET_EBADF);
        family = it->second.family;
    }
    if (addr == nullptr) return Fail(NET_EFAULT);
    bool wildcard = false;
    if (family == AF_INET_SCE) {
        if (addrlen < sizeof(SockaddrIn)) return Fail(NET_EINVAL);
        SockaddrIn in;
        std::memcpy(&in, addr, sizeof(in));
        if (in.family != AF_INET_SCE) return Fail(NET_EAFNOSUPPORT);
        if (in.addr == 0) {
            wildcard = true;
            const std::uint8_t loopback[4] = {127, 0, 0, 1};
            std::memcpy(&in.addr, loopback, 4);
        } else if (!IsLoopbackV4(in.addr)) {
            return Fail(NET_EADDRNOTAVAIL);
        }
        in.len = sizeof(in);
        if (bind_nid_postfix(s, &in, sizeof(in)) != 0) return FailFromKernel();
    } else {
        if (addrlen < sizeof(SockaddrIn6)) return Fail(NET_EINVAL);
        SockaddrIn6 in6;
        std::memcpy(&in6, addr, sizeof(in6));
        if (in6.family != AF_INET6_SCE) return Fail(NET_EAFNOSUPPORT);
        if (IsZero(in6.addr, 16)) {
            wildcard = true;
            in6.addr[15] = 1;
        } else if (!IsLoopbackV6(in6.addr)) {
            return Fail(NET_EADDRNOTAVAIL);
        }
        in6.len = sizeof(in6);
        if (bind_nid_postfix(s, &in6, sizeof(in6)) != 0) return FailFromKernel();
    }
    auto& net = Net();
    std::lock_guard lock(net.mutex);
    const auto it = net.sockets.find(s);
    if (it != net.sockets.end()) {
        it->second.bound = true;
        it->second.wildcardBound = wildcard;
    }
    return 0;
}

int APS5_VABI sceNetGetsockname_nid_postfix(int s, void* addr, std::uint32_t* addrlen) {
    bool wildcard;
    {
        auto& net = Net();
        std::lock_guard lock(net.mutex);
        const auto it = net.sockets.find(s);
        if (it == net.sockets.end()) return Fail(NET_EBADF);
        wildcard = it->second.wildcardBound;
    }
    if (addr == nullptr || addrlen == nullptr) return Fail(NET_EINVAL);
    std::uint8_t full[28]{};
    std::uint32_t length = sizeof(full);
    if (getsockname_nid_postfix(s, full, &length) != 0) return FailFromKernel();
    if (wildcard) {  // the guest bound INADDR_ANY / in6addr_any: report that, not the host loopback
        if (full[1] == AF_INET_SCE) std::memset(full + 4, 0, 4);
        else std::memset(full + 8, 0, 16);
    }
    const std::uint32_t copied = std::min(*addrlen, length);
    std::memcpy(addr, full, copied);
    *addrlen = copied;
    return 0;
}

int APS5_VABI sceNetSetsockopt_nid_postfix(int s, int level, int optname, const void* optval, std::uint32_t optlen) {
    {
        auto& net = Net();
        std::lock_guard lock(net.mutex);
        if (net.sockets.find(s) == net.sockets.end()) return Fail(NET_EBADF);
    }
    if (level == SOL_SOCKET_SCE &&
        (optname == SO_NBIO || optname == SO_SNDTIMEO_SCE || optname == SO_RCVTIMEO_SCE || optname == SO_SNDTIMEO_BSD ||
         optname == SO_RCVTIMEO_BSD)) {
        if (optval == nullptr || optlen < sizeof(int)) return Fail(NET_EINVAL);
        int value;
        std::memcpy(&value, optval, sizeof(value));
        if (optname == SO_NBIO) {
            const int flags = fcntl_nid_postfix(s, kKernelFGetFl);
            if (flags < 0) return FailFromKernel();
            const int wanted = value != 0 ? (flags | kKernelONonblock) : (flags & ~kKernelONonblock);
            if (fcntl_nid_postfix(s, kKernelFSetFl, wanted & 7) != 0) return FailFromKernel();
        } else if (value < 0) {
            return Fail(NET_EINVAL);
        }
        auto& net = Net();
        std::lock_guard lock(net.mutex);
        const auto it = net.sockets.find(s);
        if (it == net.sockets.end()) return Fail(NET_EBADF);
        if (optname == SO_NBIO) it->second.nonblocking = value != 0;
        else if (optname == SO_SNDTIMEO_SCE || optname == SO_SNDTIMEO_BSD) it->second.sendTimeoutUs = value;
        else it->second.recvTimeoutUs = value;
        return 0;
    }
    return setsockopt_nid_postfix(s, level, optname, optval, optlen) == 0 ? 0 : FailFromKernel();
}

int APS5_VABI sceNetSendto_nid_postfix(int s, const void* msg, std::size_t len, int flags, const void* to, std::uint32_t tolen) {
    SocketMeta meta;
    {
        auto& net = Net();
        std::lock_guard lock(net.mutex);
        const auto it = net.sockets.find(s);
        if (it == net.sockets.end()) return Fail(NET_EBADF);
        meta = it->second;
    }
    if ((flags & ~MSG_DONTWAIT_SCE) != 0) return Fail(NET_EOPNOTSUPP);
    if (to != nullptr) {
        if (tolen < 2) return Fail(NET_EINVAL);
        const auto* bytes = static_cast<const std::uint8_t*>(to);
        if (bytes[1] == AF_INET_SCE && tolen >= sizeof(SockaddrIn)) {
            SockaddrIn in;
            std::memcpy(&in, to, sizeof(in));
            if (!IsLoopbackV4(in.addr)) return Fail(NET_ENETUNREACH);  // no route off the console
        } else if (bytes[1] == AF_INET6_SCE && tolen >= sizeof(SockaddrIn6)) {
            SockaddrIn6 in6;
            std::memcpy(&in6, to, sizeof(in6));
            if (!IsLoopbackV6(in6.addr)) return Fail(NET_ENETUNREACH);
        } else {
            return Fail(bytes[1] == AF_INET_SCE || bytes[1] == AF_INET6_SCE ? NET_EINVAL : NET_EAFNOSUPPORT);
        }
    }
    if (to != nullptr && !meta.bound) {
        // Implicit bind of an unbound socket: the wildcard, i.e. the loopback address on the host, never the
        // host's LAN interfaces.
        std::uint8_t any[sizeof(SockaddrIn6)]{};
        any[0] = meta.family == AF_INET_SCE ? sizeof(SockaddrIn) : sizeof(SockaddrIn6);
        any[1] = static_cast<std::uint8_t>(meta.family);
        if (const int error = sceNetBind_nid_postfix(s, any, any[0])) return error;
    }
    if (!meta.nonblocking && ((flags & MSG_DONTWAIT_SCE) != 0 || meta.sendTimeoutUs > 0))
        if (const int error = WaitReady(s, 0x4, (flags & MSG_DONTWAIT_SCE) != 0 ? 0 : meta.sendTimeoutUs)) return Fail(error);
    const std::int64_t sent = sendto_nid_postfix(s, msg, len, kKernelNoSignal, to, to != nullptr ? tolen : 0);
    return sent < 0 ? FailFromKernel() : static_cast<int>(sent);
}

int APS5_VABI sceNetRecvfrom_nid_postfix(int s, void* buf, std::size_t len, int flags, void* from, std::uint32_t* fromlen) {
    SocketMeta meta;
    {
        auto& net = Net();
        std::lock_guard lock(net.mutex);
        const auto it = net.sockets.find(s);
        if (it == net.sockets.end()) return Fail(NET_EBADF);
        meta = it->second;
    }
    if ((flags & ~(MSG_PEEK_SCE | MSG_DONTWAIT_SCE)) != 0) return Fail(NET_EOPNOTSUPP);
    if (from != nullptr && fromlen == nullptr) return Fail(NET_EINVAL);
    if (!meta.nonblocking && ((flags & MSG_DONTWAIT_SCE) != 0 || meta.recvTimeoutUs > 0))
        if (const int error = WaitReady(s, 0x1, (flags & MSG_DONTWAIT_SCE) != 0 ? 0 : meta.recvTimeoutUs)) return Fail(error);
    const std::int64_t received = recvfrom_nid_postfix(s, buf, len, flags & MSG_PEEK_SCE, from, fromlen);
    return received < 0 ? FailFromKernel() : static_cast<int>(received);
}

// Fills up to n SceNetSockInfo entries: socket s, or every libSceNet socket when s < 0. Returns the count.
int APS5_VABI sceNetGetSockInfo_nid_postfix(int s, SockInfo* info, int n, int flags) {
    (void)flags;  // SCE_NET_SOCKINFO_TIME_WAIT: no socket lingers in TIME_WAIT on loopback-only sockets
    if (n < 0 || (n > 0 && info == nullptr)) return Fail(NET_EINVAL);
    std::vector<std::pair<int, SocketMeta>> chosen;
    {
        auto& net = Net();
        std::lock_guard lock(net.mutex);
        if (s >= 0) {
            const auto it = net.sockets.find(s);
            if (it == net.sockets.end()) return Fail(NET_EBADF);
            chosen.emplace_back(*it);
        } else {
            for (const auto& entry : net.sockets) chosen.emplace_back(entry);
        }
    }
    int written = 0;
    for (const auto& [id, meta] : chosen) {
        if (written == n) break;
        SockInfo entry{};
        std::memcpy(entry.name, meta.name.c_str(), meta.name.size() + 1);
        entry.s = id;
        entry.socketType = static_cast<std::int8_t>(meta.type);
        entry.state = SOCKINFO_STATE_OPENED;
        entry.flags = SOCKINFO_F_SELF | (meta.nonblocking ? SOCKINFO_F_NONBLOCK : 0) | (meta.family == AF_INET6_SCE ? SOCKINFO_F_IPV6 : 0);
        if (meta.family == AF_INET_SCE) {
            SockaddrIn local{};
            std::uint32_t length = sizeof(local);
            if (getsockname_nid_postfix(id, &local, &length) == 0) {
                entry.localAdr = meta.wildcardBound ? 0 : local.addr;
                entry.localPort = local.port;
            }
        }
        std::memcpy(&info[written++], &entry, sizeof(entry));
    }
    return written;
}

// ---- epoll --------------------------------------------------------------------------------------------------

int APS5_VABI sceNetEpollCreate_nid_postfix(const char* name, int flags) {
    if (name == nullptr || flags != 0) return Fail(NET_EINVAL);
    auto& net = Net();
    std::lock_guard lock(net.mutex);
    const int id = net.nextEpoll++;
    net.epolls[id].name = std::string(name).substr(0, 31);
    return id;
}

int APS5_VABI sceNetEpollDestroy_nid_postfix(int eid) {
    auto& net = Net();
    {
        std::lock_guard lock(net.mutex);
        if (net.epolls.erase(eid) == 0) return Fail(NET_EBADF);
    }
    net.changed.notify_all();
    return 0;
}

int APS5_VABI sceNetEpollControl_nid_postfix(int eid, int op, int id, const EpollEvent* event) {
    if (op != EPOLL_CTL_ADD_SCE && op != EPOLL_CTL_MOD_SCE && op != EPOLL_CTL_DEL_SCE) return Fail(NET_EINVAL);
    if (op != EPOLL_CTL_DEL_SCE && event == nullptr) return Fail(NET_EINVAL);
    auto& net = Net();
    {
        std::lock_guard lock(net.mutex);
        const auto ep = net.epolls.find(eid);
        if (ep == net.epolls.end()) return Fail(NET_EBADF);
        if (net.sockets.find(id) == net.sockets.end()) return Fail(NET_EBADF);
        auto& registrations = ep->second.registrations;
        const auto found = registrations.find(id);
        if (op == EPOLL_CTL_ADD_SCE) {
            if (found != registrations.end()) return Fail(NET_EEXIST);
            registrations[id] = *event;
        } else if (found == registrations.end()) {
            return Fail(NET_ENOENT);
        } else if (op == EPOLL_CTL_MOD_SCE) {
            found->second = *event;
        } else {
            registrations.erase(found);
        }
    }
    net.changed.notify_all();
    return 0;
}

int APS5_VABI sceNetEpollWait_nid_postfix(int eid, EpollEvent* events, int maxevents, int timeout) {
    if (events == nullptr || maxevents <= 0 || timeout < -1) return Fail(NET_EINVAL);
    auto& net = Net();
    const auto start = std::chrono::steady_clock::now();
    const auto remainingUs = [&]() -> std::int64_t {
        if (timeout < 0) return -1;
        const auto spent = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        return std::max<std::int64_t>(0, timeout - spent);
    };
    constexpr std::int64_t kSliceUs = 100000;  // re-check registrations and destruction at least every 100 ms
    for (;;) {
        std::vector<std::pair<int, EpollEvent>> watched;
        {
            std::unique_lock lock(net.mutex);
            const auto ep = net.epolls.find(eid);
            if (ep == net.epolls.end()) return Fail(NET_EBADF);
            watched.assign(ep->second.registrations.begin(), ep->second.registrations.end());
            if (watched.empty()) {
                const std::int64_t left = remainingUs();
                if (left == 0) return 0;
                const auto slice = std::chrono::microseconds(left < 0 ? kSliceUs : std::min(left, kSliceUs));
                net.changed.wait_for(lock, slice);
                continue;
            }
        }
        std::vector<KernelPoll> polls;
        for (const auto& [id, event] : watched) {
            short wanted = 0;
            if (event.events & EPOLLIN_SCE) wanted |= 0x1;
            if (event.events & EPOLLOUT_SCE) wanted |= 0x4;
            polls.push_back({id, wanted, 0});
        }
        const std::int64_t left = remainingUs();
        const std::int64_t wait = left < 0 ? kSliceUs : std::min(left, kSliceUs);
        const int ready = poll_nid_postfix(polls.data(), static_cast<std::uint32_t>(polls.size()), static_cast<int>((wait + 999) / 1000));
        if (ready < 0) return FailFromKernel();
        int count = 0;
        for (std::size_t i = 0; i < polls.size() && count < maxevents; ++i) {
            const short got = polls[i].revents;
            std::uint32_t fired = 0;
            if (got & 0x1) fired |= EPOLLIN_SCE;
            if (got & 0x4) fired |= EPOLLOUT_SCE;
            if (got & (0x8 | 0x20)) fired |= EPOLLERR_SCE;
            if (got & 0x10) fired |= EPOLLHUP_SCE;
            if (fired == 0) continue;
            EpollEvent out{};
            out.events = fired;
            out.ident = static_cast<std::uint64_t>(watched[i].first);
            out.data = watched[i].second.data;
            events[count++] = out;
        }
        if (count > 0) return count;
        {
            std::lock_guard lock(net.mutex);
            if (net.epolls.find(eid) == net.epolls.end()) return Fail(NET_EBADF);
        }
        if (remainingUs() == 0) return 0;
    }
}

// ---- resolver -----------------------------------------------------------------------------------------------

int APS5_VABI sceNetResolverCreate_nid_postfix(const char* name, int memid, int flags) {
    (void)memid;
    if (name == nullptr || flags != 0) return Fail(NET_EINVAL);
    auto& net = Net();
    std::lock_guard lock(net.mutex);
    const int id = net.nextResolver++;
    net.resolvers[id] = std::string(name).substr(0, 31);
    return id;
}

int APS5_VABI sceNetResolverDestroy_nid_postfix(int rid) {
    auto& net = Net();
    std::lock_guard lock(net.mutex);
    return net.resolvers.erase(rid) != 0 ? 0 : Fail(NET_EBADF);
}

}  // extern "C"

namespace {
int CheckResolver(int rid, int flags) {
    if ((flags & ~(RESOLVER_ASYNC | RESOLVER_START_NTOA_DISABLE_IPADDRESS)) != 0) return NET_EINVAL;
    auto& net = Net();
    std::lock_guard lock(net.mutex);
    return net.resolvers.find(rid) != net.resolvers.end() ? 0 : NET_EBADF;
}

// A dotted-quad IPv4 literal (the only name the resolver can answer without a DNS server).
bool Ipv4Literal(const char* hostname, std::uint32_t& address) {
    return __inet_pton_nid_postfix(AF_INET_SCE, hostname, &address) == 1;
}
}  // namespace

extern "C" {

int APS5_VABI sceNetResolverStartNtoa_nid_postfix(int rid, const char* hostname, std::uint32_t* addr, int timeout, int retry,
                                                  int flags) {
    (void)timeout;
    (void)retry;
    if (hostname == nullptr || addr == nullptr) return Fail(NET_EINVAL);
    if (const int error = CheckResolver(rid, flags)) return Fail(error);
    std::uint32_t literal;
    if ((flags & RESOLVER_START_NTOA_DISABLE_IPADDRESS) == 0 && Ipv4Literal(hostname, literal)) {
        *addr = literal;
        return 0;
    }
    return Fail(NET_RESOLVER_ENODNS);
}

int APS5_VABI sceNetResolverStartNtoaMultipleRecords_nid_postfix(int rid, const char* hostname, ResolverInfo* info, int timeout,
                                                                 int retry, int flags) {
    (void)timeout;
    (void)retry;
    if (hostname == nullptr || info == nullptr) return Fail(NET_EINVAL);
    if (const int error = CheckResolver(rid, flags)) return Fail(error);
    std::uint32_t literal;
    if ((flags & RESOLVER_START_NTOA_DISABLE_IPADDRESS) == 0 && Ipv4Literal(hostname, literal)) {
        ResolverInfo result{};
        std::memcpy(result.addrs[0].addr, &literal, sizeof(literal));
        result.addrs[0].af = AF_INET_SCE;
        result.records = 1;
        result.dns4records = 1;
        std::memcpy(info, &result, sizeof(result));
        return 0;
    }
    return Fail(NET_RESOLVER_ENODNS);
}

// Reverse lookup needs a DNS server (PTR query); even literals have no name offline.
int APS5_VABI sceNetResolverStartAton_nid_postfix(int rid, const std::uint32_t* addr, char* hostname, int len, int timeout, int retry,
                                                  int flags) {
    (void)timeout;
    (void)retry;
    if (addr == nullptr || hostname == nullptr || len <= 0) return Fail(NET_EINVAL);
    if (const int error = CheckResolver(rid, flags & RESOLVER_ASYNC)) return Fail(error);
    return Fail(NET_RESOLVER_ENODNS);
}

}  // extern "C"

APS5_EXPORT("HQOwnfMGipQ", sceNetErrnoLoc_nid_postfix);
APS5_EXPORT("iWQWrwiSt8A", sceNetHtons_nid_postfix);
APS5_EXPORT("dgJBaeJnGpo", sceNetPoolCreate_nid_postfix);
APS5_EXPORT("K7RlrTkI-mw", sceNetPoolDestroy_nid_postfix);
APS5_EXPORT("8Kcp5d-q1Uo", sceNetInetPton_nid_postfix);
APS5_EXPORT("9vA2aW+CHuA", sceNetInetNtop_nid_postfix);
APS5_EXPORT("6Oc0bLsIYe0", sceNetGetMacAddress_nid_postfix);
APS5_EXPORT("Q4qBuN-c0ZM", sceNetSocket_nid_postfix);
APS5_EXPORT("45ggEzakPJQ", sceNetSocketClose_nid_postfix);
APS5_EXPORT("bErx49PgxyY", sceNetBind_nid_postfix);
APS5_EXPORT("hoOAofhhRvE", sceNetGetsockname_nid_postfix);
APS5_EXPORT("2mKX2Spso7I", sceNetSetsockopt_nid_postfix);
APS5_EXPORT("gvD1greCu0A", sceNetSendto_nid_postfix);
APS5_EXPORT("304ooNZxWDY", sceNetRecvfrom_nid_postfix);
APS5_EXPORT("hLuXdjHnhiI", sceNetGetSockInfo_nid_postfix);
APS5_EXPORT("SF47kB2MNTo", sceNetEpollCreate_nid_postfix);
APS5_EXPORT("Inp1lfL+Jdw", sceNetEpollDestroy_nid_postfix);
APS5_EXPORT("ZVw46bsasAk", sceNetEpollControl_nid_postfix);
APS5_EXPORT("drjIbDbA7UQ", sceNetEpollWait_nid_postfix);
APS5_EXPORT("C4UgDHHPvdw", sceNetResolverCreate_nid_postfix);
APS5_EXPORT("kJlYH5uMAWI", sceNetResolverDestroy_nid_postfix);
APS5_EXPORT("Nd91WaWmG2w", sceNetResolverStartNtoa_nid_postfix);
APS5_EXPORT("RCCY01Xd+58", sceNetResolverStartNtoaMultipleRecords_nid_postfix);
APS5_EXPORT("Apb4YDxKsRI", sceNetResolverStartAton_nid_postfix);
