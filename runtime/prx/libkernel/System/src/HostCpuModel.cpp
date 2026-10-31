// HostCpuModel() for the native Mac port — replaces AnyPS5 core/libs/prx/libkernel/System/src/HostCpu.cpp
// (GPL-2.0, commit 5507642) for the one function the ported libkernel still uses (sysctl hw.model).
//
// AnyPS5's HostCpu.cpp reads the x86 CPUID brand string and refuses hosts that lack PS5 CPU features; on
// arm64 there is no CPUID and the recompiler, not the host, decides which x86 features exist (PRX_AUDIT §2:
// "delete on arm64"). hw.model keeps AnyPS5's meaning — the host CPU's brand string — read from
// machdep.cpu.brand_string on Darwin ("Apple M5") and from /proc/cpuinfo on the Linux test host.
#include "prx/libkernel/System/include/HostCpu.hpp"

#include <fstream>
#include <string>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

std::string HostCpuModel() {
#if defined(__APPLE__)
    char brand[256] = {};
    std::size_t size = sizeof(brand);
    if (::sysctlbyname("machdep.cpu.brand_string", brand, &size, nullptr, 0) != 0) return {};
    return std::string(brand);
#else
    std::ifstream cpuinfo("/proc/cpuinfo");
    std::string line, implementer;
    while (std::getline(cpuinfo, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        auto key = line.substr(0, colon);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        auto value = line.substr(colon + 1);
        while (!value.empty() && value.front() == ' ') value.erase(value.begin());
        if (key == "model name" && !value.empty()) return value;
        if (key == "CPU implementer" && implementer.empty()) implementer = value;
    }
    return implementer.empty() ? std::string() : "arm64 CPU (implementer " + implementer + ")";
#endif
}
