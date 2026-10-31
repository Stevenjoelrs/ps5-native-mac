// libkernel system information (System/src: SystemConfiguration, SoftwareVersion, Sanitizer, Login, ThermalSensors).
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include <unistd.h>

#include "minitest.hpp"
#include "prx/libkernel/KernelErrors.hpp"

extern "C" {
std::int64_t sysconf_nid_postfix(int name);
int sysctlbyname_nid_postfix(const char* name, void* oldValue, std::size_t* oldLength, const void* newValue, std::size_t newLength);
int sceKernelGetAllowedSdkVersionOnSystem_nid_postfix(std::uint32_t* version);
int sceKernelIsAddressSanitizerEnabled();
int sceKernelGetCpuTemperature(int* outCelsius);
int* __error_nid_postfix();
}

TEST(sysinfo_sysconf_and_sysctl) {
    CHECK(sysconf_nid_postfix(47) == 0x4000);  // _SC_PAGESIZE: PS5 16 KiB page
    CHECK(sysconf_nid_postfix(3) == 128);      // _SC_CLK_TCK as FreeBSD on PS5
    CHECK(sysconf_nid_postfix(58) == ::sysconf(_SC_NPROCESSORS_ONLN));
    CHECK(sysconf_nid_postfix(9999) == -1 && *__error_nid_postfix() == 22);
    int ncpu = 0;
    std::size_t length = sizeof ncpu;
    CHECK(sysctlbyname_nid_postfix("hw.ncpu", &ncpu, &length, nullptr, 0) == 0 && ncpu == ::sysconf(_SC_NPROCESSORS_ONLN));
    char model[256] = {};
    length = sizeof model;
    CHECK(sysctlbyname_nid_postfix("hw.model", model, &length, nullptr, 0) == 0);
    CHECK(std::strlen(model) > 0 && length == std::strlen(model) + 1);
    std::uint64_t physmem = 0;
    length = sizeof physmem;
    CHECK(sysctlbyname_nid_postfix("hw.physmem", &physmem, &length, nullptr, 0) == 0 && physmem > 0);
}

TEST(sysinfo_versions_and_sensors) {
    std::uint32_t sdk = 0;
    CHECK(sceKernelGetAllowedSdkVersionOnSystem_nid_postfix(&sdk) == 0 && sdk != 0);
    CHECK(sceKernelIsAddressSanitizerEnabled() == 0);
    int celsius = 0;
    const int r = sceKernelGetCpuTemperature(&celsius);
    CHECK(r == 0 || r == SCE_KERNEL_ERROR_EINVAL);  // no host sensor -> EINVAL (AnyPS5 non-Linux behaviour)
    CHECK(sceKernelGetCpuTemperature(nullptr) == SCE_KERNEL_ERROR_EFAULT);
}
