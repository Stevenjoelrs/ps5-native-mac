// libSceHttp on an offline console: real contexts, templates, connections, requests, epolls and URI helpers;
// every request fails the way a console without a network configuration fails it.
//
// References: shadPS4 src/core/libraries/network/http.cpp + http_error.h (GPL-2.0-or-later; reverse-engineered
// argument checks, ID/settings inheritance template -> connection -> request, request states, the offline
// outcome SCE_HTTP_ERROR_RESOLVER_ENODNS with RESOLVER_ERR|HUP epoll events, sceHttpUriParse pool layout and
// default ports, sceHttpUriBuild), AnyPS5 core/libs/prx/libSceHttp/Export.cpp (signatures).
//
// Offline model:
//  * sceHttpSendRequest resolves the host first and there is no DNS server: the request moves to the sent
//    state with last errno SCE_HTTP_ERROR_RESOLVER_ENODNS (0x80436002), which a blocking send returns. A
//    non-blocking send returns SCE_HTTP_ERROR_EAGAIN and posts RESOLVER_ERR|HUP to the request's epoll; the next
//    send call reports the failure. No status line ever arrives, so GetStatusCode / GetResponseContentLength /
//    GetAllResponseHeaders / ReadData return SCE_HTTP_ERROR_BEFORE_SEND (no response), before and after the
//    failed send; GetLastErrno returns the failure. An aborted request reports SCE_HTTP_ERROR_ABORTED.
//  * IDs are positive and shared by templates, connections, requests and epolls; an epoll handle is its id.
//    Settings (non-blocking mode, epoll binding, headers) are copied template -> connection -> request at
//    creation.
//  * Callbacks are not part of this import set; nothing here calls guest code.
#include "prx/libc/include/General.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr int SCE_KERNEL_ERROR_EINVAL = static_cast<int>(0x80020016);
constexpr int SCE_HTTP_ERROR_BEFORE_INIT = static_cast<int>(0x80431001);
constexpr int SCE_HTTP_ERROR_OUT_OF_MEMORY = static_cast<int>(0x80431022);
constexpr int SCE_HTTP_ERROR_INVALID_ID = static_cast<int>(0x80431100);
constexpr int SCE_HTTP_ERROR_INVALID_VALUE = static_cast<int>(0x804311FE);
constexpr int SCE_HTTP_ERROR_INVALID_URL = static_cast<int>(0x80433060);
constexpr int SCE_HTTP_ERROR_UNKNOWN_SCHEME = static_cast<int>(0x80431061);
constexpr int SCE_HTTP_ERROR_BEFORE_SEND = static_cast<int>(0x80431065);
constexpr int SCE_HTTP_ERROR_AFTER_SEND = static_cast<int>(0x80431066);
constexpr int SCE_HTTP_ERROR_INVALID_VERSION = static_cast<int>(0x8043106A);
constexpr int SCE_HTTP_ERROR_UNKNOWN_METHOD = static_cast<int>(0x8043106B);
constexpr int SCE_HTTP_ERROR_ABORTED = static_cast<int>(0x80431080);
constexpr int SCE_HTTP_ERROR_EAGAIN = static_cast<int>(0x80431082);
constexpr int SCE_HTTP_ERROR_RESOLVER_ENODNS = static_cast<int>(0x80436002);

constexpr std::uint32_t NB_EVENT_HUP = 0x10;
constexpr std::uint32_t NB_EVENT_RESOLVER_ERR = 0x20000;
constexpr int HEADER_OVERWRITE = 0;
constexpr int HEADER_ADD = 1;

struct UriElement {  // SceHttpUriElement
    bool opaque;
    char* scheme;
    char* username;
    char* password;
    char* hostname;
    char* path;
    char* query;
    char* fragment;
    std::uint16_t port;
    std::uint8_t reserved[10];
};
static_assert(sizeof(UriElement) == 80 && offsetof(UriElement, port) == 64);

struct NBEvent {  // SceHttpNBEvent
    std::uint32_t events;
    std::uint32_t eventDetail;
    int id;
    void* userArg;
};
static_assert(sizeof(NBEvent) == 24);

using Headers = std::vector<std::pair<std::string, std::string>>;

struct Settings {
    bool nonblock = false;
    int epoll = 0;
    void* epollUserArg = nullptr;
    Headers headers;
};

struct Template {
    int ctx;
    std::string userAgent;
    int httpVersion;
    Settings settings;
};
struct Connection {
    int tmpl;
    std::string scheme, host;
    std::uint16_t port;
    bool keepAlive;
    Settings settings;
};
enum class RequestState { Created, Failed, Aborted };
struct Request {
    int conn;
    std::string method, url;
    std::uint64_t contentLength;
    Settings settings;
    RequestState state = RequestState::Created;
    int lastErrno = 0;
    bool failureReported = false;
};
struct Epoll {
    int ctx;
    std::deque<NBEvent> events;
    bool destroyed = false;
};

struct State {
    std::mutex mutex;
    std::condition_variable changed;
    std::set<int> contexts;
    std::map<int, Template> templates;
    std::map<int, Connection> connections;
    std::map<int, Request> requests;
    std::map<int, std::shared_ptr<Epoll>> epolls;
    int nextContext = 0;
    int nextObject = 0;
};

State& Http() {
    static State state;
    return state;
}

bool CaseEqual(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return (x | 0x20) == (y | 0x20) || x == y; });
}
bool PrefixCaseEqual(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && CaseEqual(s.substr(0, prefix.size()), prefix);
}
bool ContainsCrLf(const char* s) { return s != nullptr && std::strpbrk(s, "\r\n") != nullptr; }

// Default port of a scheme, as libhttp derives it (prefix match on HTTPS, HTTP).
std::uint16_t DefaultPort(std::string_view scheme) {
    if (scheme.size() > 0x20) return 0;
    if (PrefixCaseEqual(scheme, "HTTPS")) return 443;
    if (PrefixCaseEqual(scheme, "HTTP")) return 80;
    return 0;
}

Settings* SettingsOf(State& http, int id) {
    if (auto it = http.templates.find(id); it != http.templates.end()) return &it->second.settings;
    if (auto it = http.connections.find(id); it != http.connections.end()) return &it->second.settings;
    if (auto it = http.requests.find(id); it != http.requests.end()) return &it->second.settings;
    return nullptr;
}

void* EpollHandle(int id) { return reinterpret_cast<void*>(static_cast<std::intptr_t>(id)); }
int EpollId(void* handle) { return static_cast<int>(reinterpret_cast<std::intptr_t>(handle)); }

// RFC 3986 dot-segment removal for an absolute path ("./" and "../" segments), as sceHttpUriSweepPath.
std::string SweepPath(const std::string& path) {
    if (path.empty() || path[0] != '/') return path;
    std::vector<std::string> segments;
    std::size_t pos = 1;
    while (pos <= path.size()) {
        const std::size_t slash = path.find('/', pos);
        const bool last = slash == std::string::npos;
        const std::string segment = path.substr(pos, last ? std::string::npos : slash - pos);
        if (!last && segment == ".") {
        } else if (!last && segment == "..") {
            if (!segments.empty()) segments.pop_back();
        } else {
            segments.push_back(last ? segment : segment + "/");
        }
        if (last) break;
        pos = slash + 1;
    }
    std::string out = "/";
    for (const auto& s : segments) out += s;
    return out;
}

bool IsUserinfoChar(unsigned char c) {
    return std::isalnum(c) || std::strchr("!$%&'()*+,-.;=_~", c) != nullptr;
}

struct ParsedUri {
    bool opaque = false;
    std::string scheme, username, password, hostname, path, query, fragment;
    std::uint16_t port = 0;
};

// Parses like libhttp's sceHttpUriParse; 0 or SCE_HTTP_ERROR_INVALID_URL.
int ParseUri(const char* src, ParsedUri& out) {
    std::size_t i = 0;
    {  // scheme: up to 32 chars of [A-Za-z0-9+-.] starting with a letter, then ':'
        std::size_t n = 0;
        while (n < 0x20 && src[n] && src[n] != ':' &&
               (std::isalnum(static_cast<unsigned char>(src[n])) || std::strchr("+-.", src[n]) != nullptr))
            ++n;
        if (n > 0 && src[n] == ':' && std::isalpha(static_cast<unsigned char>(src[0]))) {
            out.scheme.assign(src, n);
            i = n + 1;
        }
    }
    if (src[i] == '/' && src[i + 1] == '/') i += 2;
    else out.opaque = true;
    {  // userinfo "user[:password]@"
        std::size_t n = 0, colon = std::string::npos;
        bool at = false;
        while (src[i + n]) {
            const unsigned char c = static_cast<unsigned char>(src[i + n]);
            if (c == '@') {
                at = true;
                break;
            }
            if (c == ':' && colon == std::string::npos) colon = n;
            else if (c >= 0x80 || !IsUserinfoChar(c)) break;
            ++n;
        }
        if (at) {
            if (colon != std::string::npos) {
                out.username.assign(src + i, colon);
                out.password.assign(src + i + colon + 1, n - colon - 1);
            } else {
                out.username.assign(src + i, n);
            }
            i += n + 1;
        }
    }
    {  // host: [IPv6] or [A-Za-z0-9-._]*, at most 254 chars
        std::size_t n = 0;
        if (src[i] == '[') {
            n = 1;
            while (src[i + n] && src[i + n] != ']') {
                const unsigned char c = static_cast<unsigned char>(src[i + n]);
                if (n == 0xFF || c >= 0x80 || !(std::isalnum(c) || std::strchr("-._:", c) != nullptr)) break;
                ++n;
            }
            if (src[i + n] != ']') return SCE_HTTP_ERROR_INVALID_URL;
            out.hostname.assign(src + i + 1, n - 1);
            i += n + 1;
        } else if (src[i] != '.') {
            while (src[i + n]) {
                const unsigned char c = static_cast<unsigned char>(src[i + n]);
                if (c >= 0x80 || !(std::isalnum(c) || std::strchr("-._", c) != nullptr)) break;
                if (++n == 0xFF) return SCE_HTTP_ERROR_INVALID_URL;
            }
            out.hostname.assign(src + i, n);
            i += n;
        }
    }
    bool explicitPort = false;
    if (src[i] == ':') {
        ++i;
        std::size_t n = 0;
        std::uint32_t port = 0;
        while (n < 5 && std::isdigit(static_cast<unsigned char>(src[i + n]))) port = port * 10 + static_cast<std::uint32_t>(src[i + n++] - '0');
        if (port > 0xFFFF || (src[i + n] != '\0' && src[i + n] != '/')) return SCE_HTTP_ERROR_INVALID_URL;
        if (n > 0) {
            explicitPort = true;
            out.port = static_cast<std::uint16_t>(port);
        }
        i += n;
    }
    if (!explicitPort) out.port = DefaultPort(out.scheme);
    {
        std::size_t n = 0;
        while (src[i + n] && src[i + n] != '?' && src[i + n] != '#')
            if (++n > 0x3FFF) return SCE_HTTP_ERROR_INVALID_URL;
        out.path = SweepPath(std::string(src + i, n));
        i += n;
    }
    if (src[i] == '?') {  // the query keeps its '?', the fragment its '#'
        std::size_t n = 1;
        while (src[i + n] && src[i + n] != '#')
            if (++n > 0x3FFF) return SCE_HTTP_ERROR_INVALID_URL;
        out.query.assign(src + i, n);
        i += n;
    }
    if (src[i] == '#') {
        const std::size_t n = std::strlen(src + i);
        if (n > 0x3FFF) return SCE_HTTP_ERROR_INVALID_URL;
        out.fragment.assign(src + i, n);
    }
    return 0;
}

// A URL a connection or request can use: http/https with a host.
int CheckUrl(const char* url, ParsedUri& parsed) {
    if (url == nullptr) return SCE_HTTP_ERROR_INVALID_URL;
    if (const int error = ParseUri(url, parsed)) return error;
    if (parsed.scheme.empty()) return SCE_HTTP_ERROR_INVALID_URL;
    if (!CaseEqual(parsed.scheme, "http") && !CaseEqual(parsed.scheme, "https")) return SCE_HTTP_ERROR_UNKNOWN_SCHEME;
    if (parsed.hostname.empty()) return SCE_HTTP_ERROR_INVALID_URL;
    return 0;
}

int CreateRequest(int connId, std::string method, const char* url, std::uint64_t contentLength) {
    ParsedUri parsed;
    {
        auto& http = Http();
        std::lock_guard lock(http.mutex);
        if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
        if (http.connections.find(connId) == http.connections.end()) return SCE_HTTP_ERROR_INVALID_ID;
    }
    if (const int error = CheckUrl(url, parsed)) return error;
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    const auto conn = http.connections.find(connId);
    if (conn == http.connections.end()) return SCE_HTTP_ERROR_INVALID_ID;
    const int id = ++http.nextObject;
    Request request;
    request.conn = connId;
    request.method = std::move(method);
    request.url = url;
    request.contentLength = contentLength;
    request.settings = conn->second.settings;
    http.requests.emplace(id, std::move(request));
    return id;
}

const char* MethodName(int method) {
    static const char* const names[] = {"GET", "POST", "HEAD", "OPTIONS", "PUT", "DELETE", "TRACE", "CONNECT", ""};
    return names[method];
}

// The response is never there offline; what a query about it returns.
int ResponseState(const Request& request) {
    return request.state == RequestState::Aborted ? SCE_HTTP_ERROR_ABORTED : SCE_HTTP_ERROR_BEFORE_SEND;
}

}  // namespace

extern "C" {

// ---- init / term --------------------------------------------------------------------------------------------

int APS5_VABI sceHttpInit_nid_postfix(int libnetMemId, int libsslCtxId, std::size_t poolSize) {
    (void)libnetMemId;
    (void)libsslCtxId;
    if (poolSize == 0) return SCE_KERNEL_ERROR_EINVAL;
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    const int id = ++http.nextContext;
    http.contexts.insert(id);
    return id;
}

// Terminating the last context deletes every template, connection, request and epoll.
int APS5_VABI sceHttpTerm_nid_postfix(int libhttpCtxId) {
    auto& http = Http();
    {
        std::lock_guard lock(http.mutex);
        if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
        if (http.contexts.erase(libhttpCtxId) == 0) return SCE_HTTP_ERROR_INVALID_ID;
        if (http.contexts.empty()) {
            for (auto& [id, epoll] : http.epolls) epoll->destroyed = true;
            http.epolls.clear();
            http.requests.clear();
            http.connections.clear();
            http.templates.clear();
        }
    }
    http.changed.notify_all();
    return 0;
}

// ---- templates / connections / requests ---------------------------------------------------------------------

int APS5_VABI sceHttpCreateTemplate_nid_postfix(int libhttpCtxId, const char* userAgent, int httpVer, int isAutoProxyConf) {
    (void)isAutoProxyConf;
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    if (http.contexts.find(libhttpCtxId) == http.contexts.end()) return SCE_HTTP_ERROR_INVALID_ID;
    if (httpVer != 1 && httpVer != 2) return SCE_HTTP_ERROR_INVALID_VERSION;  // SCE_HTTP_VERSION_1_0 / 1_1
    const int id = ++http.nextObject;
    http.templates.emplace(id, Template{libhttpCtxId, userAgent != nullptr ? userAgent : "", httpVer, {}});
    return id;
}

int APS5_VABI sceHttpDeleteTemplate_nid_postfix(int tmplId) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    return http.templates.erase(tmplId) != 0 ? 0 : SCE_HTTP_ERROR_INVALID_ID;
}

int APS5_VABI sceHttpCreateConnectionWithURL_nid_postfix(int tmplId, const char* url, int enableKeepalive) {
    {
        auto& http = Http();
        std::lock_guard lock(http.mutex);
        if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
        if (http.templates.find(tmplId) == http.templates.end()) return SCE_HTTP_ERROR_INVALID_ID;
    }
    ParsedUri parsed;
    if (const int error = CheckUrl(url, parsed)) return error;
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    const auto tmpl = http.templates.find(tmplId);
    if (tmpl == http.templates.end()) return SCE_HTTP_ERROR_INVALID_ID;
    const int id = ++http.nextObject;
    http.connections.emplace(id, Connection{tmplId, parsed.scheme, parsed.hostname, parsed.port, enableKeepalive != 0, tmpl->second.settings});
    return id;
}

int APS5_VABI sceHttpDeleteConnection_nid_postfix(int connId) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    return http.connections.erase(connId) != 0 ? 0 : SCE_HTTP_ERROR_INVALID_ID;
}

// Methods GET POST HEAD PUT DELETE TRACE and CUSTOM(8); OPTIONS and CONNECT need sceHttpCreateRequestWithURL2.
int APS5_VABI sceHttpCreateRequestWithURL_nid_postfix(int connId, int method, const char* url, std::uint64_t contentLength) {
    if (method < 0 || method > 8 || ((0x177u >> method) & 1u) == 0) {
        auto& http = Http();
        std::lock_guard lock(http.mutex);
        if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
        if (http.connections.find(connId) == http.connections.end()) return SCE_HTTP_ERROR_INVALID_ID;
        return SCE_HTTP_ERROR_UNKNOWN_METHOD;
    }
    return CreateRequest(connId, MethodName(method), url, contentLength);
}

int APS5_VABI sceHttpCreateRequestWithURL2_nid_postfix(int connId, const char* method, const char* url, std::uint64_t contentLength) {
    if (method == nullptr || method[0] == '\0' || ContainsCrLf(method) || std::strchr(method, ' ') != nullptr) {
        auto& http = Http();
        std::lock_guard lock(http.mutex);
        if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
        if (http.connections.find(connId) == http.connections.end()) return SCE_HTTP_ERROR_INVALID_ID;
        return SCE_HTTP_ERROR_INVALID_VALUE;
    }
    return CreateRequest(connId, method, url, contentLength);
}

int APS5_VABI sceHttpDeleteRequest_nid_postfix(int reqId) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    return http.requests.erase(reqId) != 0 ? 0 : SCE_HTTP_ERROR_INVALID_ID;
}

int APS5_VABI sceHttpAbortRequest_nid_postfix(int reqId) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    const auto it = http.requests.find(reqId);
    if (it == http.requests.end()) return SCE_HTTP_ERROR_INVALID_ID;
    if (it->second.state == RequestState::Created) it->second.state = RequestState::Aborted;
    return 0;
}

int APS5_VABI sceHttpAddRequestHeader_nid_postfix(int id, const char* name, const char* value, std::uint32_t mode) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    if ((mode != HEADER_OVERWRITE && mode != HEADER_ADD) || name == nullptr || value == nullptr || name[0] == '\0' ||
        ContainsCrLf(name) || ContainsCrLf(value) || std::strchr(name, ':') != nullptr)
        return SCE_HTTP_ERROR_INVALID_VALUE;
    Settings* settings = SettingsOf(http, id);
    if (settings == nullptr) return SCE_HTTP_ERROR_INVALID_ID;
    if (const auto it = http.requests.find(id); it != http.requests.end() && it->second.state != RequestState::Created)
        return it->second.state == RequestState::Aborted ? SCE_HTTP_ERROR_ABORTED : SCE_HTTP_ERROR_AFTER_SEND;
    auto& headers = settings->headers;
    if (mode == HEADER_OVERWRITE)
        headers.erase(std::remove_if(headers.begin(), headers.end(), [&](const auto& h) { return CaseEqual(h.first, name); }), headers.end());
    headers.emplace_back(name, value);
    return 0;
}

int APS5_VABI sceHttpSetNonblock_nid_postfix(int id, int isEnable) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    Settings* settings = SettingsOf(http, id);
    if (settings == nullptr) return SCE_HTTP_ERROR_INVALID_ID;
    settings->nonblock = isEnable != 0;
    return 0;
}

// ---- sending and the (absent) response ----------------------------------------------------------------------

int APS5_VABI sceHttpSendRequest_nid_postfix(int reqId, const void* postData, std::size_t size) {
    (void)postData;
    (void)size;
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    const auto it = http.requests.find(reqId);
    if (it == http.requests.end()) return SCE_HTTP_ERROR_INVALID_ID;
    Request& request = it->second;
    if (request.state == RequestState::Aborted) return SCE_HTTP_ERROR_ABORTED;
    if (request.state == RequestState::Failed) {
        // A non-blocking caller polls send until it stops returning EAGAIN: that call gets the failure.
        if (request.settings.nonblock && !request.failureReported) {
            request.failureReported = true;
            return request.lastErrno;
        }
        return SCE_HTTP_ERROR_AFTER_SEND;
    }
    // Name resolution is the first step of a send, and there is no DNS server.
    request.state = RequestState::Failed;
    request.lastErrno = SCE_HTTP_ERROR_RESOLVER_ENODNS;
    if (!request.settings.nonblock) {
        request.failureReported = true;
        return request.lastErrno;
    }
    if (request.settings.epoll != 0) {
        if (const auto ep = http.epolls.find(request.settings.epoll); ep != http.epolls.end()) {
            ep->second->events.push_back({NB_EVENT_RESOLVER_ERR | NB_EVENT_HUP, NB_EVENT_RESOLVER_ERR | NB_EVENT_HUP, reqId,
                                          request.settings.epollUserArg});
            http.changed.notify_all();
        }
    }
    return SCE_HTTP_ERROR_EAGAIN;
}

int APS5_VABI sceHttpGetLastErrno_nid_postfix(int reqId, int* errNum) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    if (errNum == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
    const auto it = http.requests.find(reqId);
    if (it == http.requests.end()) return SCE_HTTP_ERROR_INVALID_ID;
    *errNum = it->second.lastErrno;
    return 0;
}

int APS5_VABI sceHttpGetStatusCode_nid_postfix(int reqId, int* statusCode) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    if (statusCode == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
    const auto it = http.requests.find(reqId);
    if (it == http.requests.end()) return SCE_HTTP_ERROR_INVALID_ID;
    return ResponseState(it->second);
}

int APS5_VABI sceHttpGetResponseContentLength_nid_postfix(int reqId, int* result, std::uint64_t* contentLength) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    if (result == nullptr || contentLength == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
    const auto it = http.requests.find(reqId);
    if (it == http.requests.end()) return SCE_HTTP_ERROR_INVALID_ID;
    return ResponseState(it->second);
}

int APS5_VABI sceHttpGetAllResponseHeaders_nid_postfix(int reqId, char** header, std::size_t* headerSize) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    if (header == nullptr || headerSize == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
    const auto it = http.requests.find(reqId);
    if (it == http.requests.end()) return SCE_HTTP_ERROR_INVALID_ID;
    return ResponseState(it->second);
}

int APS5_VABI sceHttpReadData_nid_postfix(int reqId, void* data, std::size_t size) {
    (void)size;
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    if (data == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
    const auto it = http.requests.find(reqId);
    if (it == http.requests.end()) return SCE_HTTP_ERROR_INVALID_ID;
    return ResponseState(it->second);
}

// ---- epoll --------------------------------------------------------------------------------------------------

int APS5_VABI sceHttpCreateEpoll_nid_postfix(int libhttpCtxId, void** eh) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    if (http.contexts.find(libhttpCtxId) == http.contexts.end()) return SCE_HTTP_ERROR_INVALID_ID;
    if (eh == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
    const int id = ++http.nextObject;
    auto epoll = std::make_shared<Epoll>();
    epoll->ctx = libhttpCtxId;
    http.epolls.emplace(id, std::move(epoll));
    *eh = EpollHandle(id);
    return 0;
}

int APS5_VABI sceHttpDestroyEpoll_nid_postfix(int libhttpCtxId, void* eh) {
    auto& http = Http();
    {
        std::lock_guard lock(http.mutex);
        if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
        if (http.contexts.find(libhttpCtxId) == http.contexts.end()) return SCE_HTTP_ERROR_INVALID_ID;
        if (eh == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
        const auto it = http.epolls.find(EpollId(eh));
        if (it == http.epolls.end() || it->second->ctx != libhttpCtxId) return SCE_HTTP_ERROR_INVALID_ID;
        it->second->destroyed = true;
        http.epolls.erase(it);
    }
    http.changed.notify_all();
    return 0;
}

int APS5_VABI sceHttpSetEpoll_nid_postfix(int id, void* eh, void* userArg) {
    auto& http = Http();
    std::lock_guard lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    const int epoll = EpollId(eh);
    if (http.epolls.find(epoll) == http.epolls.end()) return SCE_HTTP_ERROR_INVALID_ID;
    Settings* settings = SettingsOf(http, id);
    if (settings == nullptr) return SCE_HTTP_ERROR_INVALID_ID;
    settings->epoll = epoll;
    settings->epollUserArg = userArg;
    return 0;
}

// Timeout in microseconds; -1 waits forever. Returns the number of events (0 on timeout or destroy).
int APS5_VABI sceHttpWaitRequest_nid_postfix(void* eh, NBEvent* nbev, int maxevents, int timeout) {
    auto& http = Http();
    std::unique_lock lock(http.mutex);
    if (http.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    if (eh == nullptr || nbev == nullptr || maxevents <= 0) return SCE_HTTP_ERROR_INVALID_VALUE;
    const auto it = http.epolls.find(EpollId(eh));
    if (it == http.epolls.end()) return SCE_HTTP_ERROR_INVALID_ID;
    const std::shared_ptr<Epoll> epoll = it->second;
    const auto ready = [&] { return !epoll->events.empty() || epoll->destroyed; };
    if (!ready() && timeout != 0) {
        if (timeout < 0) http.changed.wait(lock, ready);
        else http.changed.wait_for(lock, std::chrono::microseconds(timeout), ready);
    }
    int count = 0;
    while (count < maxevents && !epoll->events.empty()) {
        nbev[count++] = epoll->events.front();
        epoll->events.pop_front();
    }
    return count;
}

// ---- URI helpers --------------------------------------------------------------------------------------------

// Fills `out` with pointers into `pool` (scheme, user, password, host, path, query, fragment, each
// NUL-terminated, in that order); `require` receives the pool size needed. out/pool may be null to size.
int APS5_VABI sceHttpUriParse_nid_postfix(UriElement* out, const char* srcUri, void* pool, std::size_t* require, std::size_t prepare) {
    if (srcUri == nullptr) return SCE_HTTP_ERROR_INVALID_URL;
    const bool write = out != nullptr && pool != nullptr;
    if (!write && require == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
    ParsedUri parsed;
    if (const int error = ParseUri(srcUri, parsed)) return error;
    const std::string* parts[] = {&parsed.scheme, &parsed.username, &parsed.password, &parsed.hostname,
                                  &parsed.path,   &parsed.query,    &parsed.fragment};
    std::size_t needed = 0;
    for (const auto* part : parts) needed += part->size() + 1;
    if (require != nullptr) *require = needed;
    if (!write) return 0;
    if (prepare < needed) return SCE_HTTP_ERROR_OUT_OF_MEMORY;
    UriElement element{};
    char* cursor = static_cast<char*>(pool);
    char** fields[] = {&element.scheme, &element.username, &element.password, &element.hostname,
                       &element.path,   &element.query,    &element.fragment};
    for (std::size_t i = 0; i < 7; ++i) {
        std::memcpy(cursor, parts[i]->c_str(), parts[i]->size() + 1);
        *fields[i] = cursor;
        cursor += parts[i]->size() + 1;
    }
    element.opaque = parsed.opaque;
    element.port = parsed.port;
    std::memcpy(out, &element, sizeof(element));
    return 0;
}

// Builds "scheme:" "//" "user:password@" host ":port" path query fragment from the selected parts; the port is
// omitted when it is the scheme's default. `require` receives the size including the NUL.
int APS5_VABI sceHttpUriBuild_nid_postfix(char* out, std::size_t* require, std::size_t prepare, const UriElement* src, std::uint32_t option) {
    constexpr std::uint32_t WITH_SCHEME = 0x01, WITH_HOSTNAME = 0x02, WITH_PORT = 0x04, WITH_PATH = 0x08, WITH_USERNAME = 0x10,
                            WITH_PASSWORD = 0x20, WITH_QUERY = 0x40, WITH_FRAGMENT = 0x80;
    if (src == nullptr) return SCE_HTTP_ERROR_INVALID_URL;
    if (out == nullptr && require == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
    const auto field = [](const char* p) { return p != nullptr ? std::string_view(p) : std::string_view(); };
    const std::string_view scheme = field(src->scheme), username = field(src->username), password = field(src->password),
                           hostname = field(src->hostname), path = field(src->path), query = field(src->query),
                           fragment = field(src->fragment);
    std::string built;
    if ((option & WITH_SCHEME) && !scheme.empty()) {
        built.append(scheme);
        built += ':';
    }
    if (!src->opaque) built += "//";
    const bool user = (option & WITH_USERNAME) && !username.empty();
    const bool pass = (option & WITH_PASSWORD) && !password.empty();
    if (user) built.append(username);
    if (pass) {
        built += ':';
        built.append(password);
    }
    if (user || pass) built += '@';
    if ((option & WITH_HOSTNAME) && !hostname.empty()) {
        const bool ipv6 = hostname.find(':') != std::string_view::npos;
        if (ipv6) built += '[';
        built.append(hostname);
        if (ipv6) built += ']';
    }
    if ((option & WITH_PORT) && src->port != 0 && DefaultPort(scheme) != src->port) {
        built += ':';
        built += std::to_string(src->port);
    }
    if (option & WITH_PATH) built.append(path);
    if (option & WITH_QUERY) built.append(query);
    if (option & WITH_FRAGMENT) built.append(fragment);
    const std::size_t needed = built.size() + 1;
    if (require != nullptr) *require = needed;
    if (out == nullptr) return 0;
    if (prepare < needed) return SCE_HTTP_ERROR_OUT_OF_MEMORY;
    std::memcpy(out, built.c_str(), needed);
    return 0;
}

// Percent-encodes every byte outside the RFC 3986 unreserved set (ALPHA DIGIT - . _ ~) as %XX with upper-case
// hex (Kyty libNet.cpp HttpUriEscape). `require` receives the size including the NUL; out may be null to size.
// Imported by the game's sce_module/libSceNpCppWebApi.prx (REVIEW_AGC_NET F3).
int APS5_VABI sceHttpUriEscape_nid_postfix(char* out, std::size_t* require, std::size_t prepare, const char* in) {
    if (in == nullptr) return SCE_HTTP_ERROR_INVALID_VALUE;
    const auto unreserved = [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
    };
    std::size_t needed = 1;
    for (const auto* p = reinterpret_cast<const unsigned char*>(in); *p != 0; ++p) needed += unreserved(*p) ? 1 : 3;
    if (require != nullptr) *require = needed;
    if (out == nullptr) return 0;
    if (prepare < needed) return SCE_HTTP_ERROR_OUT_OF_MEMORY;
    static constexpr char kHex[] = "0123456789ABCDEF";
    char* d = out;
    for (const auto* p = reinterpret_cast<const unsigned char*>(in); *p != 0; ++p) {
        if (unreserved(*p)) {
            *d++ = static_cast<char>(*p);
        } else {
            *d++ = '%';
            *d++ = kHex[*p >> 4u];
            *d++ = kHex[*p & 0xFu];
        }
    }
    *d = '\0';
    return 0;
}

}  // extern "C"

APS5_EXPORT("A9cVMUtEp4Y", sceHttpInit_nid_postfix);
APS5_EXPORT("Ik-KpLTlf7Q", sceHttpTerm_nid_postfix);
APS5_EXPORT("0gYjPTR-6cY", sceHttpCreateTemplate_nid_postfix);
APS5_EXPORT("4I8vEpuEhZ8", sceHttpDeleteTemplate_nid_postfix);
APS5_EXPORT("qgxDBjorUxs", sceHttpCreateConnectionWithURL_nid_postfix);
APS5_EXPORT("P6A3ytpsiYc", sceHttpDeleteConnection_nid_postfix);
APS5_EXPORT("Aeu5wVKkF9w", sceHttpCreateRequestWithURL_nid_postfix);
APS5_EXPORT("Cnp77podkCU", sceHttpCreateRequestWithURL2_nid_postfix);
APS5_EXPORT("qe7oZ+v4PWA", sceHttpDeleteRequest_nid_postfix);
APS5_EXPORT("hvG6GfBMXg8", sceHttpAbortRequest_nid_postfix);
APS5_EXPORT("EY28T2bkN7k", sceHttpAddRequestHeader_nid_postfix);
APS5_EXPORT("s2-NPIvz+iA", sceHttpSetNonblock_nid_postfix);
APS5_EXPORT("1e2BNwI-XzE", sceHttpSendRequest_nid_postfix);
APS5_EXPORT("0onIrKx9NIE", sceHttpGetLastErrno_nid_postfix);
APS5_EXPORT("0a2TBNfE3BU", sceHttpGetStatusCode_nid_postfix);
APS5_EXPORT("yuO2H2Uvnos", sceHttpGetResponseContentLength_nid_postfix);
APS5_EXPORT("aCYPMSUIaP8", sceHttpGetAllResponseHeaders_nid_postfix);
APS5_EXPORT("P5pdoykPYTk", sceHttpReadData_nid_postfix);
APS5_EXPORT("6381dWF+xsQ", sceHttpCreateEpoll_nid_postfix);
APS5_EXPORT("wYhXVfS2Et4", sceHttpDestroyEpoll_nid_postfix);
APS5_EXPORT("-xm7kZQNpHI", sceHttpSetEpoll_nid_postfix);
APS5_EXPORT("qISjDHrxONc", sceHttpWaitRequest_nid_postfix);
APS5_EXPORT("IWalAn-guFs", sceHttpUriParse_nid_postfix);
APS5_EXPORT("5LZA+KPISVA", sceHttpUriBuild_nid_postfix);
APS5_EXPORT("YuOW3dDAKYc", sceHttpUriEscape_nid_postfix);
