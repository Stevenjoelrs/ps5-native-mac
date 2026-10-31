#ifndef CORE_LIBS_PRX_LIBSCEAGC_DCBSTATE_INCLUDE_WORKLOAD_HPP
#define CORE_LIBS_PRX_LIBSCEAGC_DCBSTATE_INCLUDE_WORKLOAD_HPP

#include <cstdint>
#include "SceTypes.hpp"

// Port: workload-stream marker packets shared by the Dcb and Acb builders (DcbState/src/Workload.cpp).
namespace Agc::Workload {

constexpr std::uint32_t ActivePacketWords = 18;
constexpr std::uint32_t CompletePacketWords = 12;
constexpr std::uint32_t InactivePacketWords = 12;

std::uint32_t* Active(CommandBuffer* buf, std::uint32_t streamId, const std::uint32_t* workloadIds, std::uint32_t workloadCount, const char* function);
std::uint32_t* Complete(CommandBuffer* buf, std::uint32_t streamId, std::uint32_t workloadId, const char* function);
std::uint32_t* Inactive(CommandBuffer* buf, std::uint32_t streamId, const char* function);

}  // namespace Agc::Workload

#endif
