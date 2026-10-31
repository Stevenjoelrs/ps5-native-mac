// libSceNpEntitlementAccess for the native runtime: the entitlement lists of the installed app on a console with
// no PSN sign-in.
//
// The title imports the asynchronous list API: Initialize, Request{Unified,Service}EntitlementInfoList ->
// Poll{Unified,Service}EntitlementInfoList -> DeleteRequest. The answer is what this installation actually owns:
//   * unified (non-consumable add-on) entitlements = the add-on content packages installed for the title, one
//     entry per package directory under the guest mount /addcont (directory name = entitlement label, 1..16
//     characters). The runtime config mounts no /addcont for Silent Hill (rt/mounts: app0, savedata, temp,
//     download0) and the title ships no add-on content, so its list is empty: hit_num 0, request done.
//   * service (consumable) entitlements are balances kept by the PSN server only; nothing is installed locally,
//     so that list is always empty.
// The installed set is read when the request is made (a request is a snapshot) and the request completes
// immediately: Poll returns 0 (done) at once, never > 0 (in progress).
//
// Signatures from the Silent Hill eboot (static disassembly of data/eboot.elf, never executed):
//   0xedb056  Initialize(&init_param 32 B zeroed, &boot_param 32 B zeroed) after sceSysmoduleLoadModule(0x113)
//   0xeb320f / 0xeb32c8  Request{Unified,Service}EntitlementInfoList(user_id, service_label, 0, 0, param,
//             &request_id) - request_id is 64-bit (later passed in rdi as a qword)
//   0xeb28d9 / 0xeb2994  Poll{Unified,Service}EntitlementInfoList(request_id, &u32 a, list, 100, &hit_num,
//             &u32 b, &u32 c): 0 = done (reads hit_num at r8), > 0 = running (polls again), < 0 = error ->
//             DeleteRequest. Entries are 64 bytes (index << 6 at 0xeb2acc) and the title reads the
//             NUL-terminated entitlement label at entry + 0 (strlen at 0xeb2aee / 0xeb2b96).
//   0xeb28f3 / 0xeb30a4  DeleteRequest(request_id)
// Error codes: SCE_NP_ENTITLEMENT_ACCESS_ERROR_* 0x817D00xx (PS5 error list, apewalkers/PS5-Software-ErrorLookup;
// Kyty and AnyPS5 GetEntitlementKey use the same PARAMETER 0x817D0002). AnyPS5's 0x80558003/0x80558007 are not this
// library's codes.
// Choices (documented):
//   * Calls before Initialize -> NOT_INITIALIZED; Initialize is idempotent.
//   * A negative user id -> PARAMETER; a user other than the logged-in one -> USER_NOT_FOUND.
//   * Polling with the other kind's call, or an unknown id -> REQUEST_NOT_FOUND.
//   * Only the label of an entry is known from the title; the other 44 bytes of an entry are written as zero
//     (item P-NPEA-ENTRY-FIELDS). The three unknown u32 outputs of Poll are written as 0.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include "prx/libSceUserService/UserService.hpp"
#include "prx/libc/include/General.hpp"

namespace {

constexpr int kNotInitialized = static_cast<int>(0x817D0001);
constexpr int kParameter = static_cast<int>(0x817D0002);
constexpr int kRequestNotFound = static_cast<int>(0x817D0015);
constexpr int kUserNotFound = static_cast<int>(0x817D0017);
constexpr std::size_t kLabelMax = 16;

struct EntitlementInfo {           // 64 bytes per entry (eboot stride); label first
    char label[kLabelMax + 1];
    std::uint8_t padding[3];
    std::uint8_t reserved[44];
};
static_assert(sizeof(EntitlementInfo) == 64);

enum class Kind { Unified, Service };

struct Request {
    Kind kind;
    std::vector<std::string> labels;
};

struct State {
    std::mutex mutex;
    bool initialized = false;
    std::map<std::int64_t, Request> requests;
    std::int64_t next_id = 1;
};

State& Lib() {
    static State state;
    return state;
}

// Add-on content packages installed for the title: the directories under the /addcont mount, sorted.
std::vector<std::string> InstalledAddcontLabels() {
    std::vector<std::string> labels;
    std::filesystem::path root;
    try {
        root = ResolvePath_nid_no_patch("/addcont");
    } catch (const std::filesystem::filesystem_error&) {
        return labels;   // no add-on content mount: nothing installed
    }
    std::error_code error;
    if (!std::filesystem::is_directory(root, error)) return labels;
    for (const auto& entry : std::filesystem::directory_iterator(root, error)) {
        if (!entry.is_directory(error)) continue;
        const std::string name = entry.path().filename().string();
        if (!name.empty() && name.size() <= kLabelMax && name[0] != '.') labels.push_back(name);
    }
    std::sort(labels.begin(), labels.end());
    return labels;
}

int CreateRequest(Kind kind, int user_id, std::int64_t* request_id) {
    auto labels = kind == Kind::Unified ? InstalledAddcontLabels() : std::vector<std::string>{};
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (!lib.initialized) return kNotInitialized;
    if (request_id == nullptr || user_id < 0) return kParameter;
    if (user_id != USER_SERVICE_INITIAL_USER_ID) return kUserNotFound;
    const std::int64_t id = lib.next_id++;
    lib.requests.emplace(id, Request{kind, std::move(labels)});
    *request_id = id;
    return 0;
}

int PollRequest(Kind kind, std::int64_t request_id, std::uint32_t* a1, void* list, std::uint32_t list_num,
                std::uint32_t* hit_num, std::uint32_t* a5, std::uint32_t* a6) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (!lib.initialized) return kNotInitialized;
    const auto it = lib.requests.find(request_id);
    if (it == lib.requests.end() || it->second.kind != kind) return kRequestNotFound;
    if (hit_num == nullptr || (list == nullptr && list_num != 0)) return kParameter;
    const auto& labels = it->second.labels;
    const std::size_t count = std::min<std::size_t>(labels.size(), list_num);
    auto* out = static_cast<EntitlementInfo*>(list);
    for (std::size_t i = 0; i < count; ++i) {
        std::memset(&out[i], 0, sizeof(EntitlementInfo));
        std::memcpy(out[i].label, labels[i].data(), labels[i].size());
    }
    *hit_num = static_cast<std::uint32_t>(count);
    for (std::uint32_t* p : {a1, a5, a6})
        if (p != nullptr) *p = 0;
    return 0;
}

}  // namespace

extern "C" {

int APS5_VABI sceNpEntitlementAccessInitialize(const void* init_param, void* boot_param) {
    if (init_param == nullptr || boot_param == nullptr) return kParameter;
    std::memset(boot_param, 0, 32);   // SceNpEntitlementAccessBootParam: 32 reserved bytes (Kyty)
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    lib.initialized = true;
    return 0;
}

int APS5_VABI sceNpEntitlementAccessRequestUnifiedEntitlementInfoList(int user_id, std::uint32_t service_label,
                                                                      std::uint32_t a2, std::uint32_t a3,
                                                                      const void* param, std::int64_t* request_id) {
    (void)service_label;
    (void)a2;
    (void)a3;
    (void)param;
    return CreateRequest(Kind::Unified, user_id, request_id);
}

int APS5_VABI sceNpEntitlementAccessRequestServiceEntitlementInfoList(int user_id, std::uint32_t service_label,
                                                                      std::uint32_t a2, std::uint32_t a3,
                                                                      const void* param, std::int64_t* request_id) {
    (void)service_label;
    (void)a2;
    (void)a3;
    (void)param;
    return CreateRequest(Kind::Service, user_id, request_id);
}

int APS5_VABI sceNpEntitlementAccessPollUnifiedEntitlementInfoList(std::int64_t request_id, std::uint32_t* a1,
                                                                   void* list, std::uint32_t list_num,
                                                                   std::uint32_t* hit_num, std::uint32_t* a5,
                                                                   std::uint32_t* a6) {
    return PollRequest(Kind::Unified, request_id, a1, list, list_num, hit_num, a5, a6);
}

int APS5_VABI sceNpEntitlementAccessPollServiceEntitlementInfoList(std::int64_t request_id, std::uint32_t* a1,
                                                                   void* list, std::uint32_t list_num,
                                                                   std::uint32_t* hit_num, std::uint32_t* a5,
                                                                   std::uint32_t* a6) {
    return PollRequest(Kind::Service, request_id, a1, list, list_num, hit_num, a5, a6);
}

int APS5_VABI sceNpEntitlementAccessDeleteRequest(std::int64_t request_id) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (!lib.initialized) return kNotInitialized;
    return lib.requests.erase(request_id) != 0 ? 0 : kRequestNotFound;
}

// Host-only (tests).
void NpEntitlementAccessResetForTests_nid_no_patch() {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    lib.initialized = false;
    lib.requests.clear();
    lib.next_id = 1;
}

}  // extern "C"

APS5_EXPORT("jO8DM8oyego", sceNpEntitlementAccessInitialize);
APS5_EXPORT("uCZf2L27th8", sceNpEntitlementAccessRequestUnifiedEntitlementInfoList);
APS5_EXPORT("brbRxzr7qyI", sceNpEntitlementAccessRequestServiceEntitlementInfoList);
APS5_EXPORT("nAEqawEZG5s", sceNpEntitlementAccessPollUnifiedEntitlementInfoList);
APS5_EXPORT("aFv8qms6XTM", sceNpEntitlementAccessPollServiceEntitlementInfoList);
APS5_EXPORT("Z0eQj8m7XA8", sceNpEntitlementAccessDeleteRequest);
