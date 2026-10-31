// libSceAgcDriver (port of AnyPS5 libSceAgcDriver Submit/Eq/Resource/State): submission into the driver (the
// fake AgcDriver::Submit records every buffer), graphics end-of-pipe events through the libkernel equeue, every
// SCE error path, and each import reachable through its NID export.
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "fake_agc_driver.hpp"
#include "minitest.hpp"
#include "nid_pointer.hpp"
#include "prx/libSceAgcDriver/Eq/include/Event.hpp"
#include "prx/libSceAgcDriver/Eq/include/Query.hpp"
#include "prx/libSceAgcDriver/Submit/include/Acb.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "SceTypes.hpp"

extern "C" {
int sceKernelCreateEqueue(KernelEqueue* eq, const char* name);
int sceKernelDeleteEqueue(KernelEqueue eq);
int sceKernelWaitEqueue(KernelEqueue eq, KernelEvent* ev, int num, int* out, const KernelUseconds* timo);
}

NID_POINTER(agcdrv_submit_dcb, "UglJIZjGssM");
NID_POINTER(agcdrv_agr_submit_dcb, "AhGvpITrf4M");
NID_POINTER(agcdrv_submit_multi_dcbs, "6UzEidRZwkg");
NID_POINTER(agcdrv_agr_submit_multi_dcbs, "+T8Xo6LtFJI");
NID_POINTER(agcdrv_submit_acb, "gSRnr79F8tQ");
NID_POINTER(agcdrv_submit_multi_acbs, "HF3YllT3mXU");
NID_POINTER(agcdrv_add_eq_event, "w2rJhmD+dsE");
NID_POINTER(agcdrv_delete_eq_event, "DL2RXaXOy88");
NID_POINTER(agcdrv_get_eq_event_type, "5CdQTZIQPxM");
NID_POINTER(agcdrv_get_eq_context_id, "Zw7uUVPulbw");

namespace {

constexpr int InvalidArgument = static_cast<int>(0x8A6C0009u);
constexpr int InvalidSize = static_cast<int>(0x8A6C0020u);

std::size_t SubmissionCount() {
    auto& log = prxtest::FakeDriver();
    std::lock_guard lock(log.mutex);
    return log.submissions.size();
}

prxtest::FakeSubmission Submission(std::size_t index) {
    auto& log = prxtest::FakeDriver();
    std::lock_guard lock(log.mutex);
    return log.submissions.at(index);
}

}  // namespace

TEST(agcdriver_submit_dcb_and_agr_queue_graphics_ring) {
    std::array<std::uint32_t, 3> words{0xC0001000u, 1, 2};  // NOP (2 payload dwords)
    const Packet packet{words.data(), 3, 0, {}};
    const auto before = SubmissionCount();
    CHECK(Fn<int (*)(const Packet*)>(agcdrv_submit_dcb)(&packet) == 0);
    CHECK(Fn<int (*)(const Packet*)>(agcdrv_agr_submit_dcb)(&packet) == 0);
    REQUIRE(SubmissionCount() == before + 2);
    for (std::size_t i = 0; i < 2; ++i) {
        const auto s = Submission(before + i);
        CHECK(s.queue == 0);
        CHECK(s.words == std::vector<std::uint32_t>(words.begin(), words.end()));
    }
}

TEST(agcdriver_submit_validation_errors_submit_nothing) {
    const auto before = SubmissionCount();
    CHECK(sceAgcDriverSubmitDcb(nullptr) == InvalidArgument);
    const Packet nullAddress{nullptr, 4, 0, {}};
    CHECK(sceAgcDriverSubmitDcb(&nullAddress) == InvalidArgument);
    std::uint32_t word = 0;
    const Packet tooLarge{&word, 0x100000u, 0, {}};
    CHECK(sceAgcDriverSubmitDcb(&tooLarge) == InvalidSize);
    CHECK(sceAgcDriverAgrSubmitDcb(&tooLarge) == InvalidSize);
    // An empty buffer is accepted and not queued (the title's SDK wrapper returns 0 for size 0).
    const Packet empty{nullptr, 0, 0, {}};
    CHECK(sceAgcDriverSubmitDcb(&empty) == 0);
    CHECK(SubmissionCount() == before);
}

TEST(agcdriver_multi_submits_are_ordered_and_all_or_nothing) {
    std::array<std::uint32_t, 2> a{0xC0001000u, 0xA};
    std::array<std::uint32_t, 3> b{0xC0001000u ^ 0x10000u, 0xB, 0xB};
    std::uint32_t* addresses[] = {a.data(), b.data(), nullptr};
    const std::uint32_t sizes[] = {2, 3, 0};
    auto before = SubmissionCount();
    CHECK(Fn<int (*)(std::uint32_t* const*, const std::uint32_t*, std::uint32_t)>(agcdrv_submit_multi_dcbs)(addresses, sizes, 3) == 0);
    REQUIRE(SubmissionCount() == before + 2);  // the empty third entry is skipped
    CHECK(Submission(before).words[1] == 0xA && Submission(before + 1).words[1] == 0xB && Submission(before + 1).words.size() == 3);
    before = SubmissionCount();
    CHECK(Fn<int (*)(std::uint32_t* const*, const std::uint32_t*, std::uint32_t)>(agcdrv_agr_submit_multi_dcbs)(addresses, sizes, 2) == 0);
    CHECK(SubmissionCount() == before + 2);
    // A bad entry anywhere rejects the whole call before anything is queued.
    std::uint32_t* badAddresses[] = {a.data(), nullptr};
    const std::uint32_t badSizes[] = {2, 5};
    before = SubmissionCount();
    CHECK(sceAgcDriverSubmitMultiDcbs(badAddresses, badSizes, 2) == InvalidArgument);
    const std::uint32_t hugeSizes[] = {2, 0x100000u};
    CHECK(sceAgcDriverSubmitMultiDcbs(addresses, hugeSizes, 2) == InvalidSize);
    CHECK(sceAgcDriverSubmitMultiDcbs(nullptr, sizes, 1) == InvalidArgument);
    CHECK(sceAgcDriverSubmitMultiDcbs(addresses, nullptr, 1) == InvalidArgument);
    CHECK(sceAgcDriverSubmitMultiDcbs(nullptr, nullptr, 0) == 0);
    CHECK(SubmissionCount() == before);
}

TEST(agcdriver_submit_acb_queue_range) {
    std::array<std::uint32_t, 2> words{0xC0001000u, 7};
    const Packet packet{words.data(), 2, 0, {}};
    auto submitAcb = Fn<int (*)(std::uint32_t, const Packet*)>(agcdrv_submit_acb);
    const auto before = SubmissionCount();
    CHECK(submitAcb(0x20, &packet) == 0);
    CHECK(submitAcb(0x57, &packet) == 0);
    REQUIRE(SubmissionCount() == before + 2);
    CHECK(Submission(before).queue == 0x20 && Submission(before + 1).queue == 0x57);
    CHECK(submitAcb(0x1f, &packet) == InvalidArgument);
    CHECK(submitAcb(0x58, &packet) == InvalidArgument);
    CHECK(submitAcb(0, &packet) == InvalidArgument);
    CHECK(submitAcb(0x28, nullptr) == InvalidArgument);
    std::uint32_t* addresses[] = {words.data(), words.data()};
    const std::uint32_t sizes[] = {2, 1};
    auto multi = Fn<int (*)(std::uint32_t, std::uint32_t* const*, const std::uint32_t*, std::uint32_t)>(agcdrv_submit_multi_acbs);
    CHECK(multi(0x31, addresses, sizes, 2) == 0);
    CHECK(multi(0x60, addresses, sizes, 2) == InvalidArgument);
    REQUIRE(SubmissionCount() == before + 4);
    CHECK(Submission(before + 2).queue == 0x31 && Submission(before + 3).words.size() == 1);
}

TEST(agcdriver_eop_event_counts_interrupts_per_queue) {
    KernelEqueue eq = 0;
    REQUIRE(sceKernelCreateEqueue(&eq, "agc eop") == 0);
    int marker = 0;
    auto add = Fn<int (*)(KernelEqueue, int, void*)>(agcdrv_add_eq_event);
    REQUIRE(add(eq, 0, &marker) == 0);
    REQUIRE(add(eq, 0x21, nullptr) == 0);
    CHECK(add(eq, 0, &marker) == 0);  // re-adding modifies the registration (kqueue EV_ADD), not a duplicate
    AgcDriverDeliverEopInterrupt(0);
    AgcDriverDeliverEopInterrupt(0);
    AgcDriverDeliverEopInterrupt(5);  // no registration: nothing
    KernelEvent ev[4]{};
    int out = 0;
    const KernelUseconds timeout = 20000;
    REQUIRE(sceKernelWaitEqueue(eq, ev, 4, &out, &timeout) == 0);
    REQUIRE(out == 1);
    CHECK(ev[0].ident == 0 && ev[0].filter == -14 && ev[0].data == 2 && ev[0].udata == &marker);
    CHECK(Fn<int (*)(const KernelEvent*)>(agcdrv_get_eq_event_type)(&ev[0]) == 0);
    CHECK(Fn<std::uint32_t (*)(const KernelEvent*)>(agcdrv_get_eq_context_id)(&ev[0]) == 0);
    // EV_CLEAR: consumed by the wait; the next wait times out until the next interrupt.
    CHECK(sceKernelWaitEqueue(eq, ev, 4, &out, &timeout) == SCE_KERNEL_ERROR_ETIMEDOUT);
    AgcDriverDeliverEopInterrupt(0x21);
    REQUIRE(sceKernelWaitEqueue(eq, ev, 4, &out, &timeout) == 0);
    CHECK(out == 1 && ev[0].ident == 0x21 && ev[0].data == 1);
    CHECK(sceAgcDriverGetEqEventType(&ev[0]) == 0x21 && sceAgcDriverGetEqContextId(&ev[0]) == 0x21u);
    auto del = Fn<int (*)(KernelEqueue, int)>(agcdrv_delete_eq_event);
    CHECK(del(eq, 0x21) == 0);
    CHECK(del(eq, 0x21) == SCE_KERNEL_ERROR_ENOENT);
    AgcDriverDeliverEopInterrupt(0x21);
    CHECK(sceKernelWaitEqueue(eq, ev, 4, &out, &timeout) == SCE_KERNEL_ERROR_ETIMEDOUT);
    CHECK(del(eq, 0) == 0);
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    // Delivery after the queue is gone is harmless; adding to it is EBADF.
    AgcDriverDeliverEopInterrupt(0);
    CHECK(add(eq, 0, nullptr) == SCE_KERNEL_ERROR_EBADF);
    CHECK(add(0, 0, nullptr) == SCE_KERNEL_ERROR_EBADF);
    CHECK(del(eq, 0) == SCE_KERNEL_ERROR_EBADF);
}

TEST(agcdriver_eq_queries_reject_bad_events) {
    CHECK(sceAgcDriverGetEqEventType(nullptr) == SCE_KERNEL_ERROR_EINVAL);
    CHECK(sceAgcDriverGetEqContextId(nullptr) == static_cast<std::uint32_t>(SCE_KERNEL_ERROR_EINVAL));
    alignas(16) unsigned char raw[sizeof(KernelEvent) + 8]{};
    CHECK(sceAgcDriverGetEqEventType(reinterpret_cast<const KernelEvent*>(raw + 1)) == SCE_KERNEL_ERROR_EINVAL);
    KernelEvent user{};
    user.filter = -11;
    user.data = 42;
    CHECK(sceAgcDriverGetEqEventType(&user) == 42);  // non-graphics event: its data (AnyPS5)
    CHECK(sceAgcDriverGetEqContextId(&user) == static_cast<std::uint32_t>(SCE_KERNEL_ERROR_EINVAL));
    user.data = static_cast<std::intptr_t>(1) << 40;
    CHECK(sceAgcDriverGetEqEventType(&user) == SCE_KERNEL_ERROR_EINVAL);
    KernelEvent graphics{};
    graphics.filter = -14;
    graphics.ident = static_cast<std::uintptr_t>(1) << 33;
    CHECK(sceAgcDriverGetEqEventType(&graphics) == SCE_KERNEL_ERROR_EINVAL);
    CHECK(sceAgcDriverGetEqContextId(&graphics) == static_cast<std::uint32_t>(SCE_KERNEL_ERROR_EINVAL));
}

// ---- resource registration, workload streams, debugger status (Registration.cpp, Lifecycle.cpp, Status.cpp) ----

extern "C" {
uint32_t sceAgcDriverInitResourceRegistration(void);
uint32_t sceAgcDriverQueryResourceRegistrationUserMemoryRequirements(uint64_t* size_in_bytes);
int sceAgcDriverRegisterOwner(uint32_t* owner_handle, const char* name);
int sceAgcDriverRegisterDefaultOwner(uint32_t* owner_handle);
int sceAgcDriverGetDefaultOwner(uint32_t* owner_handle);
int sceAgcDriverRegisterResource(uint32_t* resource_handle, uint32_t owner_handle, const void* memory, size_t size, const char* name, uint32_t type, uint64_t user_data);
int sceAgcDriverRegisterGdsResource(uint32_t* resource_handle, uint32_t owner_handle, uint32_t gds_offset, uint32_t gds_size, const char* name, uint32_t type, uint64_t user_data);
int sceAgcDriverUnregisterResource(uint32_t resource_handle);
int sceAgcDriverUnregisterAllResourcesForOwner(uint32_t owner_handle);
int sceAgcDriverUnregisterOwnerAndResources(uint32_t owner_handle);
int sceAgcDriverGetResourceRegistrationMaxNameLength(uint32_t* max_length);
int sceAgcDriverGetOwnerName(uint32_t owner_handle, const char** name);
int sceAgcDriverGetResourceName(uint32_t resource_handle, const char** name);
int sceAgcDriverGetResourceType(uint32_t resource_handle, uint32_t* type);
int sceAgcDriverGetResourceUserData(uint32_t resource_handle, uint64_t* user_data);
int sceAgcDriverSetResourceUserData(uint32_t resource_handle, uint64_t user_data);
int sceAgcDriverGetResourceBaseAddressAndSizeInBytes(uint32_t resource_handle, void** memory, size_t* size);
int sceAgcDriverGetResourceShaderGuid(uint32_t resource_handle, void* guid);
int sceAgcDriverFindResourcesPublic(const void* callback, void* user_data);
int sceAgcDriverRegisterWorkloadStream(uint32_t stream_id, const void* stream);
int sceAgcDriverUnregisterWorkloadStream(uint32_t stream_id);
bool AgcDriverWorkloadStreamRegistered_nid_postfix(uint32_t streamId);
bool sceAgcDriverIsCaptureInProgress(void);
bool sceAgcDriverIsTraceInProgress(void);
bool sceAgcDriverIsSubmitValidationEnabled(void);
int sceAgcDriverGetShaderDebuggingStatus(void);
int sceAgcDriverRequestCaptureStart(const char* path);
int sceAgcDriverRequestCaptureStop(void);
int sceAgcDriverTriggerCapture(uint32_t mode, const char* path);
}

NID_POINTER(agcdrv_register_owner, "X-Nm5KLREeg");
NID_POINTER(agcdrv_register_resource, "W5z4eZrjEas");
NID_POINTER(agcdrv_get_resource_name, "M9yBzRKkjPc");
NID_POINTER(agcdrv_unregister_owner_and_resources, "ZLJk9r2+2Aw");
NID_POINTER(agcdrv_register_workload_stream, "3AyTaWcF-H8");
NID_POINTER(agcdrv_unregister_workload_stream, "n5ElQVYsU1A");
NID_POINTER(agcdrv_is_capture, "Ddwk4gLT5j0");
NID_POINTER(agcdrv_trigger_capture, "Xq5WmbwPTnQ");
NID_POINTER(agcdrv_query_registration_memory, "AOLcoIkQDgM");
NID_POINTER(agcdrv_init_registration, "F0Y42t-3e18");

TEST(agcdriver_resource_registry_round_trip) {
    CHECK(Fn<uint32_t (*)()>(agcdrv_init_registration)() == 0);
    uint64_t bytes = 0;
    CHECK(Fn<uint32_t (*)(uint64_t*)>(agcdrv_query_registration_memory)(&bytes) == 0 && bytes == 0x4000);
    CHECK(sceAgcDriverQueryResourceRegistrationUserMemoryRequirements(nullptr) == 0x8A6C0009u);
    uint32_t maxName = 0;
    CHECK(sceAgcDriverGetResourceRegistrationMaxNameLength(&maxName) == 0 && maxName == 0xfc);

    // The title's pattern (eboot 0x49bb590): one owner, then shader resources under it.
    char ownerName[] = "AgcShaders";
    uint32_t owner = 0;
    REQUIRE(Fn<int (*)(uint32_t*, const char*)>(agcdrv_register_owner)(&owner, ownerName) == 0);
    CHECK(owner != 0);
    ownerName[0] = 'X';  // names are copied
    const char* name = nullptr;
    CHECK(sceAgcDriverGetOwnerName(owner, &name) == 0 && std::strcmp(name, "AgcShaders") == 0);

    alignas(256) static std::uint8_t shader[512];
    uint32_t resource = 0;
    auto reg = Fn<int (*)(uint32_t*, uint32_t, const void*, size_t, const char*, uint32_t, uint64_t)>(agcdrv_register_resource);
    REQUIRE(reg(&resource, owner, shader, sizeof(shader), "ps_blit", 1, 0) == 0);
    CHECK(resource != 0 && resource != owner);
    CHECK(Fn<int (*)(uint32_t, const char**)>(agcdrv_get_resource_name)(resource, &name) == 0 && std::strcmp(name, "ps_blit") == 0);
    uint32_t type = 0;
    CHECK(sceAgcDriverGetResourceType(resource, &type) == 0 && type == 1);
    uint64_t user = 1;
    CHECK(sceAgcDriverGetResourceUserData(resource, &user) == 0 && user == 0);
    CHECK(sceAgcDriverSetResourceUserData(resource, 0x1122334455667788ull) == 0);
    CHECK(sceAgcDriverGetResourceUserData(resource, &user) == 0 && user == 0x1122334455667788ull);
    void* memory = nullptr;
    size_t size = 0;
    CHECK(sceAgcDriverGetResourceBaseAddressAndSizeInBytes(resource, &memory, &size) == 0 && memory == shader && size == sizeof(shader));

    uint32_t gds = 0;
    CHECK(sceAgcDriverRegisterGdsResource(&gds, owner, 0x100, 0x40, "counters", 7, 9) == 0);
    CHECK(sceAgcDriverGetResourceBaseAddressAndSizeInBytes(gds, &memory, &size) == 0 && reinterpret_cast<uintptr_t>(memory) == 0x100 && size == 0x40);
    uint32_t unnamed = 0;
    CHECK(reg(&unnamed, owner, shader, 16, nullptr, 0, 0) == 0);
    CHECK(sceAgcDriverGetResourceName(unnamed, &name) == 0 && name[0] == '\0');

    // Errors: null outputs, unknown handles, unknown owner, over-long names.
    CHECK(reg(nullptr, owner, shader, 16, "x", 0, 0) == InvalidArgument);
    CHECK(reg(&resource, 0xdead, shader, 16, "x", 0, 0) == InvalidArgument);
    std::string longName(0xfd, 'n');
    uint32_t rejected = 0;
    CHECK(reg(&rejected, owner, shader, 16, longName.c_str(), 0, 0) == InvalidArgument);
    CHECK(sceAgcDriverRegisterOwner(&rejected, longName.c_str()) == InvalidArgument);
    longName.pop_back();  // exactly 0xfc characters is allowed
    CHECK(sceAgcDriverRegisterOwner(&rejected, longName.c_str()) == 0);
    CHECK(sceAgcDriverUnregisterOwnerAndResources(rejected) == 0);
    CHECK(sceAgcDriverRegisterOwner(nullptr, "x") == InvalidArgument);
    CHECK(sceAgcDriverGetResourceType(0xdead, &type) == InvalidArgument);
    CHECK(sceAgcDriverGetResourceType(resource, nullptr) == InvalidArgument);
    CHECK(sceAgcDriverGetOwnerName(0xdead, &name) == InvalidArgument);
    CHECK(sceAgcDriverSetResourceUserData(0xdead, 1) == InvalidArgument);
    CHECK(sceAgcDriverGetResourceBaseAddressAndSizeInBytes(resource, nullptr, &size) == InvalidArgument);

    // Unregistration: single, all-for-owner (owner stays), owner-and-resources (owner gone).
    CHECK(sceAgcDriverUnregisterResource(unnamed) == 0);
    CHECK(sceAgcDriverUnregisterResource(unnamed) == InvalidArgument);
    CHECK(sceAgcDriverUnregisterAllResourcesForOwner(owner) == 0);
    CHECK(sceAgcDriverGetResourceName(resource, &name) == InvalidArgument);
    CHECK(sceAgcDriverGetResourceName(gds, &name) == InvalidArgument);
    CHECK(sceAgcDriverGetOwnerName(owner, &name) == 0);
    CHECK(reg(&resource, owner, shader, 16, "again", 2, 0) == 0);
    CHECK(Fn<int (*)(uint32_t)>(agcdrv_unregister_owner_and_resources)(owner) == 0);
    CHECK(sceAgcDriverGetOwnerName(owner, &name) == InvalidArgument);
    CHECK(sceAgcDriverGetResourceType(resource, &type) == InvalidArgument);
    CHECK(sceAgcDriverUnregisterOwnerAndResources(owner) == InvalidArgument);
    CHECK(sceAgcDriverUnregisterAllResourcesForOwner(owner) == InvalidArgument);

    // Documented unavailable queries.
    CHECK(sceAgcDriverGetResourceShaderGuid(resource, &user) == static_cast<int>(0x8A6C9018u));
    CHECK(sceAgcDriverFindResourcesPublic(nullptr, nullptr) == static_cast<int>(0x8A6C9018u));
}

TEST(agcdriver_default_owner_is_created_once) {
    uint32_t a = 0, b = 0, c = 0;
    REQUIRE(sceAgcDriverRegisterDefaultOwner(&a) == 0);
    CHECK(sceAgcDriverRegisterDefaultOwner(&b) == 0 && a == b);
    CHECK(sceAgcDriverGetDefaultOwner(&c) == 0 && c == a);
    const char* name = nullptr;
    CHECK(sceAgcDriverGetOwnerName(a, &name) == 0 && std::strcmp(name, "default") == 0);
    CHECK(sceAgcDriverRegisterDefaultOwner(nullptr) == InvalidArgument);
    CHECK(sceAgcDriverGetDefaultOwner(nullptr) == InvalidArgument);
    // Unregistering it clears the default; a new one gets a new handle.
    CHECK(sceAgcDriverUnregisterOwnerAndResources(a) == 0);
    CHECK(sceAgcDriverGetDefaultOwner(&c) == InvalidArgument);
    CHECK(sceAgcDriverRegisterDefaultOwner(&b) == 0 && b != a);
    CHECK(sceAgcDriverUnregisterOwnerAndResources(b) == 0);
}

TEST(agcdriver_workload_streams_register_by_id) {
    // Codes: KytyPS5 AgcDriverRegisterWorkloadStream (0x8A6C0033 bad or duplicate id, 0x8A6C0035 null descriptor).
    constexpr int BadValue = static_cast<int>(0x8A6C0033u);
    constexpr int BadArgument = static_cast<int>(0x8A6C0035u);
    const int descriptor = 0;
    auto reg = Fn<int (*)(uint32_t, const void*)>(agcdrv_register_workload_stream);
    auto unreg = Fn<int (*)(uint32_t)>(agcdrv_unregister_workload_stream);
    CHECK(!AgcDriverWorkloadStreamRegistered_nid_postfix(5));
    CHECK(reg(5, &descriptor) == 0);
    CHECK(AgcDriverWorkloadStreamRegistered_nid_postfix(5));
    CHECK(!AgcDriverWorkloadStreamRegistered_nid_postfix(6));
    CHECK(reg(5, &descriptor) == BadValue && AgcDriverWorkloadStreamRegistered_nid_postfix(5));  // already registered
    CHECK(reg(31, &descriptor) == 0 && AgcDriverWorkloadStreamRegistered_nid_postfix(31));
    CHECK(reg(0, &descriptor) == BadValue && !AgcDriverWorkloadStreamRegistered_nid_postfix(0));
    CHECK(reg(32, &descriptor) == BadValue);
    CHECK(reg(0, nullptr) == BadValue);  // the id is checked first
    CHECK(reg(7, nullptr) == BadArgument && !AgcDriverWorkloadStreamRegistered_nid_postfix(7));
    CHECK(unreg(5) == 0 && !AgcDriverWorkloadStreamRegistered_nid_postfix(5));
    CHECK(unreg(5) == 0);  // unregistered id: no-op
    CHECK(reg(5, &descriptor) == 0 && unreg(5) == 0);  // re-register after unregister
    CHECK(unreg(31) == 0);
    CHECK(unreg(0) == BadValue && unreg(40) == BadValue);
}

TEST(agcdriver_debugger_status_without_tools) {
    CHECK(!Fn<bool (*)()>(agcdrv_is_capture)());
    CHECK(!sceAgcDriverIsTraceInProgress());
    CHECK(!sceAgcDriverIsSubmitValidationEnabled());
    CHECK(sceAgcDriverGetShaderDebuggingStatus() == 1);
    CHECK(sceAgcDriverRequestCaptureStart("/data/capture") == static_cast<int>(0x8A6C1000u));
    CHECK(sceAgcDriverRequestCaptureStop() == static_cast<int>(0x8A6C1000u));
    CHECK(Fn<int (*)(uint32_t, const char*)>(agcdrv_trigger_capture)(0, "/data/c") == static_cast<int>(0x8A6C1000u));
}
