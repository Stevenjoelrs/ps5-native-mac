// libSceVoiceQoS offline endpoints/connections and SCE error codes.
#include "minitest.hpp"

#include <cstdint>
#include <vector>

extern "C" {
int VoiceQoSInit_nid_postfix(void*, std::uint32_t, std::int32_t);
int VoiceQoSEnd_nid_postfix();
int VoiceQoSCreateLocalEndpoint_nid_postfix(std::int32_t*, std::int32_t, std::int32_t, std::int32_t);
int VoiceQoSDeleteLocalEndpoint_nid_postfix(std::int32_t);
int VoiceQoSCreateRemoteEndpoint_nid_postfix(std::int32_t*);
int VoiceQoSDeleteRemoteEndpoint_nid_postfix(std::int32_t);
int VoiceQoSConnect_nid_postfix(std::int32_t*, std::int32_t, std::int32_t);
int VoiceQoSDisconnect_nid_postfix(std::int32_t);
int VoiceQoSSetLocalEndpointAttribute_nid_postfix(std::int32_t, std::int32_t, const void*, std::int32_t);
int VoiceQoSGetLocalEndpointAttribute_nid_postfix(std::int32_t, std::int32_t, void*, std::int32_t);
int VoiceQoSReadPacket_nid_postfix(std::int32_t, void*, std::uint32_t*);
int VoiceQoSWritePacket_nid_postfix(std::int32_t, const void*, std::uint32_t*);
}

namespace {
constexpr int kNotInit = static_cast<int>(0x804E0901);
constexpr int kArgumentInvalid = static_cast<int>(0x804E0902);
constexpr int kInitialized = static_cast<int>(0x804E0905);
constexpr std::int32_t kAppGame = 0x20000000;
}  // namespace

TEST(voiceqos_init_end_match_anyps5) {
    std::vector<std::uint8_t> memory(0x40000, 0xAA);
    CHECK(VoiceQoSEnd_nid_postfix() == kNotInit);
    std::int32_t id = 0;
    CHECK(VoiceQoSCreateLocalEndpoint_nid_postfix(&id, 1, 0, 0) == kNotInit);
    CHECK(VoiceQoSReadPacket_nid_postfix(1, memory.data(), nullptr) == kNotInit);
    CHECK(VoiceQoSInit_nid_postfix(nullptr, 0x40000, kAppGame) == kArgumentInvalid);
    for (std::uint32_t size : {0u, 0x3FFFFu, 0x40001u}) CHECK(VoiceQoSInit_nid_postfix(memory.data(), size, kAppGame) == kArgumentInvalid);
    for (std::int32_t type : {0, 1, 0x20000001, 0x30000000, -1}) CHECK(VoiceQoSInit_nid_postfix(memory.data(), 0x40000, type) == kArgumentInvalid);
    CHECK(VoiceQoSInit_nid_postfix(memory.data(), 0x40000, kAppGame) == 0);
    CHECK(VoiceQoSInit_nid_postfix(memory.data(), 0x40000, kAppGame) == kInitialized);
    CHECK(VoiceQoSEnd_nid_postfix() == 0);
    CHECK(VoiceQoSInit_nid_postfix(memory.data(), 0x40000, 0x10000000) == 0);
    CHECK(VoiceQoSEnd_nid_postfix() == 0);
    for (std::uint8_t byte : memory) {
        if (byte != 0xAA) {
            CHECK(byte == 0xAA);  // the block is never written
            break;
        }
    }
}

TEST(voiceqos_endpoints_connections_offline) {
    std::vector<std::uint8_t> memory(0x40000);
    CHECK(VoiceQoSInit_nid_postfix(memory.data(), 0x40000, kAppGame) == 0);
    std::int32_t local = 0, remote = 0, conn = 0, other = 0;
    CHECK(VoiceQoSCreateLocalEndpoint_nid_postfix(nullptr, 1, 0, 0) == kArgumentInvalid);
    CHECK(VoiceQoSCreateLocalEndpoint_nid_postfix(&local, 1, 0, 0) == 0);
    CHECK(VoiceQoSCreateLocalEndpoint_nid_postfix(&other, 1, 0, 0) == kArgumentInvalid);  // one per user
    CHECK(VoiceQoSCreateRemoteEndpoint_nid_postfix(nullptr) == kArgumentInvalid);
    CHECK(VoiceQoSCreateRemoteEndpoint_nid_postfix(&remote) == 0);
    CHECK(local != remote);
    CHECK(VoiceQoSConnect_nid_postfix(&conn, local, remote + 1000) == kArgumentInvalid);
    CHECK(VoiceQoSConnect_nid_postfix(nullptr, local, remote) == kArgumentInvalid);
    CHECK(VoiceQoSConnect_nid_postfix(&conn, local, remote) == 0);
    CHECK(VoiceQoSConnect_nid_postfix(&other, local, remote) == kArgumentInvalid);  // already connected

    // Attributes: settable ones round-trip; the microphone is not usable and the user is silent.
    std::int32_t value = 0;
    const std::int32_t muted = 1, bad = 2, rate = 32000;
    CHECK(VoiceQoSSetLocalEndpointAttribute_nid_postfix(local, 1, &muted, 4) == 0);
    CHECK(VoiceQoSGetLocalEndpointAttribute_nid_postfix(local, 1, &value, 4) == 0 && value == 1);
    CHECK(VoiceQoSSetLocalEndpointAttribute_nid_postfix(local, 1, &bad, 4) == kArgumentInvalid);
    CHECK(VoiceQoSSetLocalEndpointAttribute_nid_postfix(local, 4, &rate, 4) == 0);
    CHECK(VoiceQoSGetLocalEndpointAttribute_nid_postfix(local, 4, &value, 4) == 0 && value == 32000);
    CHECK(VoiceQoSGetLocalEndpointAttribute_nid_postfix(local, 5, &value, 4) == 0 && value == 0);
    CHECK(VoiceQoSGetLocalEndpointAttribute_nid_postfix(local, 6, &value, 4) == 0 && value == 1);
    CHECK(VoiceQoSSetLocalEndpointAttribute_nid_postfix(local, 5, &muted, 4) == kArgumentInvalid);  // read-only
    CHECK(VoiceQoSGetLocalEndpointAttribute_nid_postfix(local, 99, &value, 4) == kArgumentInvalid);
    CHECK(VoiceQoSGetLocalEndpointAttribute_nid_postfix(local, 1, &value, 2) == kArgumentInvalid);
    CHECK(VoiceQoSGetLocalEndpointAttribute_nid_postfix(local, 1, nullptr, 4) == kArgumentInvalid);
    CHECK(VoiceQoSGetLocalEndpointAttribute_nid_postfix(remote, 1, &value, 4) == kArgumentInvalid);

    // Packets: nothing captured to read; written packets are consumed.
    std::uint8_t packet[256] = {1, 2, 3};
    std::uint32_t size = sizeof(packet);
    CHECK(VoiceQoSReadPacket_nid_postfix(conn, packet, &size) == 0 && size == 0);
    CHECK(VoiceQoSReadPacket_nid_postfix(conn, packet, nullptr) == kArgumentInvalid);
    CHECK(VoiceQoSReadPacket_nid_postfix(conn + 77, packet, &size) == kArgumentInvalid);
    size = 3;
    CHECK(VoiceQoSWritePacket_nid_postfix(conn, packet, &size) == 0 && size == 3);
    CHECK(VoiceQoSWritePacket_nid_postfix(conn, nullptr, &size) == kArgumentInvalid);

    // Deleting an endpoint drops its connections.
    CHECK(VoiceQoSDeleteRemoteEndpoint_nid_postfix(remote) == 0);
    CHECK(VoiceQoSDeleteRemoteEndpoint_nid_postfix(remote) == kArgumentInvalid);
    CHECK(VoiceQoSDisconnect_nid_postfix(conn) == kArgumentInvalid);
    CHECK(VoiceQoSCreateRemoteEndpoint_nid_postfix(&remote) == 0);
    CHECK(VoiceQoSConnect_nid_postfix(&conn, local, remote) == 0);
    CHECK(VoiceQoSDisconnect_nid_postfix(conn) == 0);
    CHECK(VoiceQoSDeleteLocalEndpoint_nid_postfix(local) == 0);
    CHECK(VoiceQoSDeleteLocalEndpoint_nid_postfix(local) == kArgumentInvalid);
    CHECK(VoiceQoSEnd_nid_postfix() == 0);
    CHECK(VoiceQoSDeleteRemoteEndpoint_nid_postfix(remote) == kNotInit);
}
