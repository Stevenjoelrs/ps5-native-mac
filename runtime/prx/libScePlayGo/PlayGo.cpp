#include "prx/libc/include/General.hpp"

#include <cstdint>

namespace {
// Kyty src/libs/errno.h PLAYGO_ERROR_* (AnyPS5 libScePlayGo/Export.cpp uses the same values).
constexpr int SCE_PLAYGO_ERROR_NOT_INITIALIZED = static_cast<int>(0x80B20005);
constexpr int SCE_PLAYGO_ERROR_BAD_HANDLE = static_cast<int>(0x80B20009);
constexpr int SCE_PLAYGO_ERROR_BAD_POINTER = static_cast<int>(0x80B2000A);
constexpr int SCE_PLAYGO_ERROR_BAD_SIZE = static_cast<int>(0x80B2000B);
constexpr int SCE_PLAYGO_ERROR_BAD_SPEED = static_cast<int>(0x80B2000D);
constexpr int SCE_PLAYGO_ERROR_BAD_LOCUS = static_cast<int>(0x80B20010);
bool g_initialized = false;
constexpr int kHandle = 1;
int Chunks(const std::uint16_t* chunks, std::uint32_t count) { return !chunks ? SCE_PLAYGO_ERROR_BAD_POINTER : count == 0 ? SCE_PLAYGO_ERROR_BAD_SIZE : 0; }
}

extern "C" {
int APS5_VABI PlayGoInitialize_nid_postfix(const void* params) { if (!params) return SCE_PLAYGO_ERROR_BAD_POINTER; g_initialized = true; return 0; }
int APS5_VABI PlayGoTerminate_nid_postfix() { if (!g_initialized) return SCE_PLAYGO_ERROR_NOT_INITIALIZED; g_initialized = false; return 0; }
int APS5_VABI PlayGoOpen_nid_postfix(int* out_handle, const void* param) { (void)param; if (!out_handle) return SCE_PLAYGO_ERROR_BAD_POINTER; if (!g_initialized) return SCE_PLAYGO_ERROR_NOT_INITIALIZED; *out_handle = kHandle; return 0; }
int APS5_VABI PlayGoClose_nid_postfix(int handle) { return handle == kHandle ? 0 : SCE_PLAYGO_ERROR_BAD_HANDLE; }
int APS5_VABI PlayGoGetLocus_nid_postfix(int handle, const std::uint16_t* chunks, std::uint32_t count, std::int8_t* loci) { if (handle != kHandle) return SCE_PLAYGO_ERROR_BAD_HANDLE; if (!loci) return SCE_PLAYGO_ERROR_BAD_POINTER; if (const int e = Chunks(chunks, count)) return e; for (std::uint32_t i = 0; i < count; ++i) loci[i] = 3; return 0; }
int APS5_VABI PlayGoGetInstallSpeed_nid_postfix(int handle, std::int32_t* speed) { if (handle != kHandle) return SCE_PLAYGO_ERROR_BAD_HANDLE; if (!speed) return SCE_PLAYGO_ERROR_BAD_POINTER; *speed = 2; return 0; }
int APS5_VABI PlayGoSetInstallSpeed_nid_postfix(int handle, std::int32_t speed) { if (handle != kHandle) return SCE_PLAYGO_ERROR_BAD_HANDLE; return speed >= 0 && speed <= 2 ? 0 : SCE_PLAYGO_ERROR_BAD_SPEED; }
int APS5_VABI PlayGoPrefetch_nid_postfix(int handle, const std::uint16_t* chunks, std::uint32_t count, std::int8_t locus) { if (handle != kHandle) return SCE_PLAYGO_ERROR_BAD_HANDLE; if (const int e = Chunks(chunks, count)) return e; return locus >= 0 && locus <= 3 ? 0 : SCE_PLAYGO_ERROR_BAD_LOCUS; }
int APS5_VABI PlayGoGetEta_nid_postfix(int handle, const std::uint16_t* chunks, std::uint32_t count, std::int64_t* eta) { if (handle != kHandle) return SCE_PLAYGO_ERROR_BAD_HANDLE; if (!eta) return SCE_PLAYGO_ERROR_BAD_POINTER; if (const int e = Chunks(chunks, count)) return e; *eta = 0; return 0; }
int APS5_VABI PlayGoGetProgress_nid_postfix(int handle, const std::uint16_t* chunks, std::uint32_t count, void* progress) { if (handle != kHandle) return SCE_PLAYGO_ERROR_BAD_HANDLE; if (!progress) return SCE_PLAYGO_ERROR_BAD_POINTER; if (const int e = Chunks(chunks, count)) return e; auto* values = static_cast<std::uint64_t*>(progress); values[0] = values[1] = count; return 0; }
}

APS5_EXPORT("ts6GlZOKRrE", PlayGoInitialize_nid_postfix);
APS5_EXPORT("MPe0EeBGM-E", PlayGoTerminate_nid_postfix);
APS5_EXPORT("M1Gma1ocrGE", PlayGoOpen_nid_postfix);
APS5_EXPORT("Uco1I0dlDi8", PlayGoClose_nid_postfix);
APS5_EXPORT("uWIYLFkkwqk", PlayGoGetLocus_nid_postfix);
APS5_EXPORT("rvBSfTimejE", PlayGoGetInstallSpeed_nid_postfix);
APS5_EXPORT("4AAcTU9R3XM", PlayGoSetInstallSpeed_nid_postfix);
APS5_EXPORT("-Q1-u1a7p0g", PlayGoPrefetch_nid_postfix);
APS5_EXPORT("v6EZ-YWRdMs", PlayGoGetEta_nid_postfix);
APS5_EXPORT("-RJWNMK3fC8", PlayGoGetProgress_nid_postfix);
