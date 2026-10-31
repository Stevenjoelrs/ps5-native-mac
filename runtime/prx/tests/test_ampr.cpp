#include "minitest.hpp"

#include "prx/libSceAmpr/Ampr.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <sys/wait.h>
#include <unistd.h>

extern "C" {
int AmprCommandBufferConstructor_nid_postfix(void*);
int AmprCommandBufferSetBuffer_nid_postfix(void*, void*, std::uint32_t);
int AmprCommandBufferReset_nid_postfix(void*);
void* AmprCommandBufferClearBuffer_nid_postfix(void*);
std::uint32_t AmprCommandBufferGetNumCommands_nid_postfix(void*);
std::uint64_t AmprCommandBufferGetCurrentOffset_nid_postfix(void*);
int AmprCommandBufferNop_nid_postfix(void*, std::uint32_t);
int AmprCommandBufferWriteAddress_nid_postfix(void*, volatile std::uint64_t*, std::uint64_t,
                                              std::uint32_t);
int AmprCommandBufferWriteCounter_nid_postfix(void*, std::uint8_t, std::uint8_t, std::uint64_t,
                                              std::uint8_t, std::uint32_t);
int AmprCommandBufferWaitOnAddress_nid_postfix(void*, volatile std::uint64_t*, std::uint64_t,
                                               std::uint8_t, std::uint8_t);
int sceKernelAprSubmitCommandBuffer(const rt::ampr::CommandBuffer*, std::uint32_t);
int AmprAprCommandBufferMapBegin_nid_postfix(void*, std::uint64_t, std::uint64_t, std::int32_t,
                                             std::int32_t);
int AmprAprCommandBufferMapEnd_nid_postfix(void*);
int AmprAprCommandBufferResetGatherScatterState_nid_postfix(void*, std::uint64_t, std::uint64_t);
std::uint64_t AmprMeasureCommandSizeReadFile_nid_postfix(std::uint64_t, std::uint64_t,
                                                         std::uint64_t, std::uint64_t);
}

TEST(ampr_records_are_guest_layout_and_bounded) {
    rt::ampr::CommandBuffer object{};
    std::array<std::uint8_t, 512> storage{};
    CHECK(AmprCommandBufferConstructor_nid_postfix(&object) == 0);
    CHECK(AmprCommandBufferSetBuffer_nid_postfix(&object, storage.data(), storage.size()) == 0);
    CHECK(AmprCommandBufferSetBuffer_nid_postfix(&object, storage.data(), storage.size()) < 0);
    CHECK(AmprCommandBufferNop_nid_postfix(&object, 1) == 0);
    std::uint64_t destination = 0;
    CHECK(AmprCommandBufferWriteAddress_nid_postfix(&object, &destination, 0x1234, 0) == 0);
    CHECK(AmprCommandBufferWriteCounter_nid_postfix(&object, 3, 1, 7, 0, 0) == 0);
    CHECK(AmprCommandBufferWaitOnAddress_nid_postfix(&object, &destination, 0x1234, 0, 0) == 0);
    CHECK(AmprCommandBufferGetNumCommands_nid_postfix(&object) == 4);
    CHECK(AmprCommandBufferGetCurrentOffset_nid_postfix(&object) > 0);
    CHECK(AmprCommandBufferReset_nid_postfix(&object) == 0);
    CHECK(AmprCommandBufferGetCurrentOffset_nid_postfix(&object) == 0);
    CHECK(AmprCommandBufferClearBuffer_nid_postfix(&object) == storage.data());
}

TEST(ampr_map_and_measurement_surface) {
    rt::ampr::CommandBuffer object{};
    std::array<std::uint8_t, 512> storage{};
    CHECK(AmprCommandBufferConstructor_nid_postfix(&object) == 0);
    CHECK(AmprCommandBufferSetBuffer_nid_postfix(&object, storage.data(), storage.size()) == 0);
    CHECK(AmprAprCommandBufferMapBegin_nid_postfix(&object, 0x400000, 0x4000, 0, 3) == 0);
    CHECK(AmprAprCommandBufferMapEnd_nid_postfix(&object) == 0);
    CHECK(AmprAprCommandBufferMapEnd_nid_postfix(&object) < 0);
    CHECK(AmprAprCommandBufferResetGatherScatterState_nid_postfix(&object, 0, 0) == 0);
    Apr::CommandHeader reset{};
    std::memcpy(&reset, storage.data() + object.offset - sizeof(reset), sizeof(reset));
    CHECK(reset.opcode == Apr::Opcode::ResetGatherScatterState);
    CHECK(AmprMeasureCommandSizeReadFile_nid_postfix(0, 0x100000, 0x1000, 0) ==
          sizeof(Apr::ReadFileCommand));
    CHECK(AmprMeasureCommandSizeReadFile_nid_postfix(0, 0, 0x1000, 0) !=
          sizeof(Apr::ReadFileCommand));
}

// Submitting starts libkernel's persistent APR queue workers. They run in a forked child so the test process stays
// single-threaded for the fork()-based libc exit and VideoOut tests that follow (TSan refuses to start threads in a
// child forked from a multi-threaded parent; LeakSanitizer in such a child cannot see the worker stacks).
TEST(ampr_record_executes_through_libkernel_apr) {
    std::fflush(stdout);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        rt::ampr::CommandBuffer object{};
        std::array<std::uint8_t, 128> storage{};
        std::uint64_t destination = 0;
        int failed = 0;
        failed |= AmprCommandBufferConstructor_nid_postfix(&object) != 0 ? 1 : 0;
        failed |= AmprCommandBufferSetBuffer_nid_postfix(&object, storage.data(), storage.size()) != 0 ? 2 : 0;
        failed |= AmprCommandBufferWriteAddress_nid_postfix(&object, &destination, 0xfeedfaceu, 0) != 0 ? 4 : 0;
        failed |= sceKernelAprSubmitCommandBuffer(&object, 0) != 0 ? 8 : 0;
        failed |= destination != 0xfeedfaceu ? 16 : 0;
        _exit(failed);
    }
    int raw = 0;
    CHECK(waitpid(pid, &raw, 0) == pid);
    CHECK(WIFEXITED(raw));
    CHECK(WEXITSTATUS(raw) == 0);
}
