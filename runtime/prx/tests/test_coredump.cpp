// libkernel libSceCoredump (port of AnyPS5 System/src/Coredump.cpp) outside a core dump handler: the handler
// is recorded (host crashes never become guest core dumps) and user-data writes report that no dump is running.
#include <cstdint>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "nid_pointer.hpp"

extern "C" {
int sceCoredumpRegisterCoredumpHandler(std::uint64_t handler, std::size_t stack_size, std::uint64_t context);
int sceCoredumpUnregisterCoredumpHandler(void);
std::int64_t sceCoredumpWriteUserData(const void* data, std::size_t size);
}
NID_POINTER(g_nidRegisterHandler, "8zLSfEfW5AU");
NID_POINTER(g_nidWriteUserData, "Dbbkj6YHWdo");

namespace {

constexpr std::int64_t kNotInCoredumpHandler = static_cast<int>(0x81180003u);

TEST(coredump_register_handler_outside_dump) {
    prxtest::EnsureNativeBridge();
    CHECK(Fn<int (*)(std::uint64_t, std::size_t, std::uint64_t)>(g_nidRegisterHandler)(0x10000, 0x4000, 0x20000) == 0);
    CHECK(sceCoredumpRegisterCoredumpHandler(0x10000, 0x4000, 0x20000) == 0);
    CHECK(sceCoredumpUnregisterCoredumpHandler() == 0);
}

TEST(coredump_write_user_data_reports_not_in_handler) {
    prxtest::EnsureNativeBridge();
    const char data[16] = "user data";
    CHECK(Fn<std::int64_t (*)(const void*, std::size_t)>(g_nidWriteUserData)(data, sizeof(data)) == kNotInCoredumpHandler);
    CHECK(sceCoredumpWriteUserData(data, 1) == kNotInCoredumpHandler);
}

}  // namespace
