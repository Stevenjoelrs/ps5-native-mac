// libSceVoiceQoS (voice-chat endpoints) for an offline console.
//
// NIDs: all twelve imports resolve with prx/tools/nid.py to the PS4/PS5 SDK names (Init, End, Create/Delete
// Local/RemoteEndpoint, Connect, Disconnect, Set/GetLocalEndpointAttribute, Read/WritePacket).
// Signatures follow the SDK (and shadPS4 libraries/voice: CreateLocalEndpoint(int* id, int user,
// int device_in, int device_out), GetLocalEndpointAttribute(int id, int attr, void* value, int size)).
// Init/End and their codes are AnyPS5 core/libs/prx/libSceVoiceQoS/Export.cpp (memory block exactly
// 0x40000 bytes, app type 0x20000000 or 0x10000000; NOT_INIT 0x804E0901, ARGUMENT_INVALID 0x804E0902,
// INITIALIZED 0x804E0905; the block is never touched).
//
// Offline semantics: endpoints and connections are real handle tables with full argument validation.
// The runtime captures no microphone, so a local endpoint reports MIC_USABLE = 0 and SILENT_STATE = 1, and
// ReadPacket produces no voice packet (*size = 0). WritePacket accepts packets for a live connection; with
// no network transport the only producer would be the title itself, and voice-chat playback of remote
// voice is not routed to the host output (item AF-VOICEQOS-PLAYBACK).
// Invalid ids and exhausted tables return ARGUMENT_INVALID: the SDK's more specific codes for those cases
// are not recovered (item AF-VOICEQOS-CODES), and ARGUMENT_INVALID is the documented failure class.
#include "prx/libc/include/General.hpp"

#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>

namespace {

constexpr int SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT = static_cast<int>(0x804E0901);
constexpr int SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID = static_cast<int>(0x804E0902);
constexpr int SCE_VOICE_ERROR_LIBVOICEQOS_INITIALIZED = static_cast<int>(0x804E0905);

constexpr std::int32_t VOICE_QOS_APP_TYPE_GAME = 0x20000000;
constexpr std::int32_t VOICE_QOS_APP_TYPE_10000000 = 0x10000000;
constexpr std::uint32_t VOICE_QOS_MEMORY_SIZE = 0x40000;

// SceVoiceQoSAttributeId for local endpoints, in SDK enum order (inferred from the enum's declaration
// order; item AF-VOICEQOS-CODES tracks confirming the values at the title's call sites).
constexpr std::int32_t ATTR_MIC_VOLUME = 0;
constexpr std::int32_t ATTR_MIC_MUTE = 1;
constexpr std::int32_t ATTR_SPEAKER_VOLUME = 2;
constexpr std::int32_t ATTR_SPEAKER_MUTE = 3;
constexpr std::int32_t ATTR_DESIRED_OUT_BIT_RATE = 4;
constexpr std::int32_t ATTR_MIC_USABLE = 5;   // read-only
constexpr std::int32_t ATTR_SILENT_STATE = 6; // read-only
constexpr std::int32_t kDefaultBitRate = 16000;

constexpr std::size_t kLocalEndpointsMax = 4;    // SCE_USER_SERVICE_MAX_LOGIN_USERS
constexpr std::size_t kRemoteEndpointsMax = 32;
constexpr std::size_t kConnectionsMax = 128;

struct LocalEndpoint {
    std::int32_t user = 0;
    std::int32_t device_in = 0;
    std::int32_t device_out = 0;
    std::int32_t mic_volume = 0;
    std::int32_t mic_mute = 0;
    std::int32_t speaker_volume = 0;
    std::int32_t speaker_mute = 0;
    std::int32_t bit_rate = kDefaultBitRate;
};

struct Connection {
    std::int32_t local = 0;
    std::int32_t remote = 0;
};

std::mutex g_mutex;
bool g_initialized = false;
std::int32_t g_next_id = 1;
std::map<std::int32_t, LocalEndpoint> g_locals;
std::map<std::int32_t, bool> g_remotes;
std::map<std::int32_t, Connection> g_connections;

std::int32_t NextId() {
    const std::int32_t id = g_next_id;
    g_next_id = g_next_id == INT32_MAX ? 1 : g_next_id + 1;
    return id;
}

void DropConnections(bool local, std::int32_t id) {
    for (auto it = g_connections.begin(); it != g_connections.end();) {
        const bool match = local ? it->second.local == id : it->second.remote == id;
        it = match ? g_connections.erase(it) : std::next(it);
    }
}

}  // namespace

extern "C" {

int APS5_VABI VoiceQoSInit_nid_postfix(void* memory, std::uint32_t memory_size, std::int32_t app_type) {
    std::lock_guard lock(g_mutex);
    if (g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_INITIALIZED;
    if (memory == nullptr || memory_size != VOICE_QOS_MEMORY_SIZE ||
        (app_type != VOICE_QOS_APP_TYPE_GAME && app_type != VOICE_QOS_APP_TYPE_10000000)) {
        return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    }
    g_initialized = true;
    return 0;
}

int APS5_VABI VoiceQoSEnd_nid_postfix() {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    g_initialized = false;
    g_locals.clear();
    g_remotes.clear();
    g_connections.clear();
    return 0;
}

int APS5_VABI VoiceQoSCreateLocalEndpoint_nid_postfix(std::int32_t* local_id, std::int32_t user_id, std::int32_t device_in, std::int32_t device_out) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    if (local_id == nullptr || user_id < 0 || g_locals.size() >= kLocalEndpointsMax) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    for (const auto& [id, endpoint] : g_locals) {
        if (endpoint.user == user_id) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;  // one endpoint per user
    }
    LocalEndpoint endpoint;
    endpoint.user = user_id;
    endpoint.device_in = device_in;
    endpoint.device_out = device_out;
    const std::int32_t id = NextId();
    g_locals.emplace(id, endpoint);
    *local_id = id;
    return 0;
}

int APS5_VABI VoiceQoSDeleteLocalEndpoint_nid_postfix(std::int32_t local_id) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    if (g_locals.erase(local_id) == 0) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    DropConnections(true, local_id);
    return 0;
}

int APS5_VABI VoiceQoSCreateRemoteEndpoint_nid_postfix(std::int32_t* remote_id) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    if (remote_id == nullptr || g_remotes.size() >= kRemoteEndpointsMax) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    const std::int32_t id = NextId();
    g_remotes.emplace(id, true);
    *remote_id = id;
    return 0;
}

int APS5_VABI VoiceQoSDeleteRemoteEndpoint_nid_postfix(std::int32_t remote_id) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    if (g_remotes.erase(remote_id) == 0) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    DropConnections(false, remote_id);
    return 0;
}

int APS5_VABI VoiceQoSConnect_nid_postfix(std::int32_t* connection_id, std::int32_t local_id, std::int32_t remote_id) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    if (connection_id == nullptr || g_locals.count(local_id) == 0 || g_remotes.count(remote_id) == 0 ||
        g_connections.size() >= kConnectionsMax) {
        return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    }
    for (const auto& [id, c] : g_connections) {
        if (c.local == local_id && c.remote == remote_id) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    }
    const std::int32_t id = NextId();
    g_connections.emplace(id, Connection{local_id, remote_id});
    *connection_id = id;
    return 0;
}

int APS5_VABI VoiceQoSDisconnect_nid_postfix(std::int32_t connection_id) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    return g_connections.erase(connection_id) != 0 ? 0 : SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
}

int APS5_VABI VoiceQoSSetLocalEndpointAttribute_nid_postfix(std::int32_t local_id, std::int32_t attribute_id, const void* value, std::int32_t size) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    const auto it = g_locals.find(local_id);
    if (it == g_locals.end() || value == nullptr || size != static_cast<std::int32_t>(sizeof(std::int32_t))) {
        return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    }
    std::int32_t v = 0;
    std::memcpy(&v, value, sizeof(v));
    LocalEndpoint& e = it->second;
    switch (attribute_id) {
        case ATTR_MIC_VOLUME: e.mic_volume = v; return 0;
        case ATTR_MIC_MUTE:
            if (v != 0 && v != 1) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
            e.mic_mute = v;
            return 0;
        case ATTR_SPEAKER_VOLUME: e.speaker_volume = v; return 0;
        case ATTR_SPEAKER_MUTE:
            if (v != 0 && v != 1) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
            e.speaker_mute = v;
            return 0;
        case ATTR_DESIRED_OUT_BIT_RATE:
            if (v <= 0) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
            e.bit_rate = v;
            return 0;
        default: return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;  // read-only (MIC_USABLE, SILENT_STATE) or unknown
    }
}

int APS5_VABI VoiceQoSGetLocalEndpointAttribute_nid_postfix(std::int32_t local_id, std::int32_t attribute_id, void* value, std::int32_t size) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    const auto it = g_locals.find(local_id);
    if (it == g_locals.end() || value == nullptr || size != static_cast<std::int32_t>(sizeof(std::int32_t))) {
        return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    }
    const LocalEndpoint& e = it->second;
    std::int32_t v = 0;
    switch (attribute_id) {
        case ATTR_MIC_VOLUME: v = e.mic_volume; break;
        case ATTR_MIC_MUTE: v = e.mic_mute; break;
        case ATTR_SPEAKER_VOLUME: v = e.speaker_volume; break;
        case ATTR_SPEAKER_MUTE: v = e.speaker_mute; break;
        case ATTR_DESIRED_OUT_BIT_RATE: v = e.bit_rate; break;
        case ATTR_MIC_USABLE: v = 0; break;    // no microphone is captured by the runtime
        case ATTR_SILENT_STATE: v = 1; break;  // so the local user is always silent
        default: return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    }
    std::memcpy(value, &v, sizeof(v));
    return 0;
}

int APS5_VABI VoiceQoSReadPacket_nid_postfix(std::int32_t connection_id, void* data, std::uint32_t* size) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    if (g_connections.count(connection_id) == 0 || data == nullptr || size == nullptr) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    *size = 0;  // no captured voice to send
    return 0;
}

int APS5_VABI VoiceQoSWritePacket_nid_postfix(std::int32_t connection_id, const void* data, std::uint32_t* size) {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return SCE_VOICE_ERROR_LIBVOICEQOS_NOT_INIT;
    if (g_connections.count(connection_id) == 0 || data == nullptr || size == nullptr) return SCE_VOICE_ERROR_LIBVOICEQOS_ARGUMENT_INVALID;
    return 0;  // the whole packet (*size bytes) is consumed
}

}  // extern "C"

APS5_EXPORT("U8IfNl6-Css", VoiceQoSInit_nid_postfix);
APS5_EXPORT("ATRGkmbolVM", VoiceQoSEnd_nid_postfix);
APS5_EXPORT("lvNClhNHzxI", VoiceQoSCreateLocalEndpoint_nid_postfix);
APS5_EXPORT("kE0kdvcHTiY", VoiceQoSDeleteLocalEndpoint_nid_postfix);
APS5_EXPORT("iqQQW2cBmWU", VoiceQoSCreateRemoteEndpoint_nid_postfix);
APS5_EXPORT("H4zqFaDhHW4", VoiceQoSDeleteRemoteEndpoint_nid_postfix);
APS5_EXPORT("kLU6hhXsa2A", VoiceQoSConnect_nid_postfix);
APS5_EXPORT("j9Xt85krooc", VoiceQoSDisconnect_nid_postfix);
APS5_EXPORT("F7wS7FbfumQ", VoiceQoSSetLocalEndpointAttribute_nid_postfix);
APS5_EXPORT("eZu2RP0Ma3w", VoiceQoSGetLocalEndpointAttribute_nid_postfix);
APS5_EXPORT("PWokFqab5q4", VoiceQoSReadPacket_nid_postfix);
APS5_EXPORT("SpxLratrO1Q", VoiceQoSWritePacket_nid_postfix);
