// libSceNpTrophy2 for the native runtime: real local trophies on an offline (PSN signed-out) console.
//
// Sources: KytyPS5 src/libs/libTrophy.cpp @16a7fe6 (structure layouts with static_asserts, context rules,
// NIDs), the PS5 error list (psdevwiki "Error Codes"; github.com/apewalkers/PS5-Software-ErrorLookup
// Default.csv, SCE_NP_TROPHY2_ERROR_* 0x805539xx), and the Silent Hill eboot's own call sites (static
// disassembly, never executed):
//   0xe73370  CreateContext(&ctx, user, label, 0); CreateHandle(&h); RegisterContext(ctx, h, 0); on failure
//             DestroyHandle(h), DestroyContext(ctx)
//   0xe73b9b  GetGameInfo(ctx, h, &details, NULL), reads num_trophies (+4)
//   0xe73c69  GetTrophyInfoArray(ctx, h, 0, n, details[n] (stride 0x520 = 1312), data[n] (stride 0x20), &count)
//   0xe79f9f  RegisterUnlockCallback(fn, obj); 0xe7a2cd UnregisterUnlockCallback()
//   handler 0xe7a000(rdi, esi, rdx = obj): callback(context, trophy id, userdata) (inferred: esi is used as
//             the trophy id, rdx is the registered userdata)
// Trophy data, persistence and unlock rules: TrophyStore.hpp. AnyPS5's version reported one fake bronze
// trophy and never unlocked anything; it is not used.
//
// Choices (documented, codes from the PS5 list):
//   * user id < 0 -> INVALID_USER_ID; a user other than the logged-in one (libSceUserService has exactly
//     USER_SERVICE_INITIAL_USER_ID) -> USER_NOT_FOUND. Kyty answered INVALID_ARGUMENT for any negative id.
//   * RegisterContext without trophyNN.ucp -> TITLE_CONF_NOT_INSTALLED (Kyty); an unparsable one ->
//     UCP_FILE_BROKEN.
//   * Handles are real objects: unknown handles -> INVALID_HANDLE (Kyty ignored the handle).
//   * Icons are not decoded (the title imports none of the icon calls); they stay unexported.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

#include "prx/libSceNpTrophy2/TrophyStore.hpp"
#include "prx/libSceUserService/UserService.hpp"
#include "prx/libc/include/General.hpp"
#include "rt/guest_call.hpp"

namespace {

constexpr int kInvalidArgument = static_cast<int>(0x80553904);
constexpr int kInvalidHandle = static_cast<int>(0x80553908);
constexpr int kInvalidContext = static_cast<int>(0x80553909);
constexpr int kInvalidTrophyId = static_cast<int>(0x8055390A);
constexpr int kInvalidGroupId = static_cast<int>(0x8055390B);
constexpr int kContextAlreadyExists = static_cast<int>(0x80553910);
constexpr int kUserNotFound = static_cast<int>(0x80553917);
constexpr int kContextExceedsMax = static_cast<int>(0x8055391B);
constexpr int kInvalidUserId = static_cast<int>(0x8055391D);
constexpr int kTitleConfNotInstalled = static_cast<int>(0x8055391E);
constexpr int kNotRegistered = static_cast<int>(0x80553920);
constexpr int kAlreadyRegistered = static_cast<int>(0x80553921);
constexpr int kUcpFileBroken = static_cast<int>(0x8055398A);
constexpr std::size_t kMaxContexts = 8;   // Kyty: CONTEXT_EXCEEDS_MAX at the 9th

struct Progress {
    std::int32_t type;          // 1: the value is meaningful (progressive trophy)
    std::uint8_t reserved[4];
    std::uint64_t value;
};

struct GameDetails {
    std::uint32_t num_groups, num_trophies, num_platinum, num_gold, num_silver, num_bronze;
    char title[128];
};

struct GameData {
    std::uint32_t unlocked_trophies, unlocked_platinum, unlocked_gold, unlocked_silver, unlocked_bronze;
    std::uint32_t progress_percentage;
};

struct GroupDetails {
    std::int32_t group_id;
    std::uint32_t num_trophies, num_platinum, num_gold, num_silver, num_bronze;
    char title[128];
};

struct GroupData {
    std::int32_t group_id;
    std::uint32_t unlocked_trophies, unlocked_platinum, unlocked_gold, unlocked_silver, unlocked_bronze;
    std::uint32_t progress_percentage;
    std::uint8_t reserved[4];
};

struct Details {
    std::int32_t trophy_id;
    std::int32_t trophy_grade;
    std::int32_t group_id;
    bool hidden;
    bool has_reward;
    std::uint8_t reserved2[2];
    Progress target;
    char name[128];
    char description[1024];
    char reward[128];
};

struct Data {
    std::int32_t trophy_id;
    bool unlocked;
    std::uint8_t reserved[3];
    Progress progress;
    std::uint64_t timestamp_tick;
};

static_assert(sizeof(GameDetails) == 152 && sizeof(GameData) == 24);
static_assert(sizeof(GroupDetails) == 152 && sizeof(GroupData) == 32);
static_assert(sizeof(Details) == 1312 && sizeof(Data) == 32);
static_assert(offsetof(Details, target) == 16 && offsetof(Details, name) == 32 && offsetof(Data, timestamp_tick) == 24);

struct Context {
    int user;
    std::uint32_t label;
    bool registered = false;
};

struct State {
    std::mutex mutex;
    std::map<int, Context> contexts;
    std::set<int> handles;
    int next_context = 1;
    int next_handle = 1;
    std::uint64_t callback = 0;   // guest function
    std::uint64_t userdata = 0;
};

State& Lib() {
    static State state;
    return state;
}

void CopyText(char* dst, std::size_t size, const std::string& src) {
    std::snprintf(dst, size, "%s", src.c_str());
}

// Counts by grade, optionally restricted to one group (Kyty GetProgress / Percentage: platinum excluded
// from the percentage, gold:silver:bronze weighted 6:2:1).
struct Counts {
    std::uint32_t total = 0, earned = 0;
    std::uint32_t total_grade[5] = {}, earned_grade[5] = {};
    std::uint32_t Percentage() const {
        const std::uint32_t points = total_grade[2] * 6 + total_grade[3] * 2 + total_grade[4];
        const std::uint32_t got = earned_grade[2] * 6 + earned_grade[3] * 2 + earned_grade[4];
        return points == 0 ? 0 : got * 100 / points;
    }
};

Counts Count(const rt::trophy::Package& p, const rt::trophy::UnlockState& s, const int* group) {
    Counts c;
    for (const auto& [id, t] : p.trophies) {
        if (group != nullptr && t.group_id != *group) continue;
        if (t.grade < 1 || t.grade > 4) continue;
        ++c.total;
        ++c.total_grade[t.grade];
        if (s.IsUnlocked(id)) {
            ++c.earned;
            ++c.earned_grade[t.grade];
        }
    }
    return c;
}

template <class D, class G>
void FillCounts(const Counts& c, D* details, G* data) {
    if (details != nullptr) {
        details->num_trophies = c.total;
        details->num_platinum = c.total_grade[1];
        details->num_gold = c.total_grade[2];
        details->num_silver = c.total_grade[3];
        details->num_bronze = c.total_grade[4];
    }
    if (data != nullptr) {
        data->unlocked_trophies = c.earned;
        data->unlocked_platinum = c.earned_grade[1];
        data->unlocked_gold = c.earned_grade[2];
        data->unlocked_silver = c.earned_grade[3];
        data->unlocked_bronze = c.earned_grade[4];
        data->progress_percentage = c.Percentage();
    }
}

void FillGroup(const rt::trophy::Package& p, const rt::trophy::UnlockState& s, int group, GroupDetails* details, GroupData* data) {
    const Counts c = Count(p, s, &group);
    if (details != nullptr) {
        std::memset(details, 0, sizeof(*details));
        details->group_id = group;
        CopyText(details->title, sizeof(details->title), p.groups.at(group));
    }
    if (data != nullptr) {
        std::memset(data, 0, sizeof(*data));
        data->group_id = group;
    }
    FillCounts(c, details, data);
}

void FillTrophy(const rt::trophy::Trophy& t, const rt::trophy::UnlockState& s, Details* details, Data* data) {
    const bool unlocked = s.IsUnlocked(t.id);
    if (details != nullptr) {
        std::memset(details, 0, sizeof(*details));
        details->trophy_id = t.id;
        details->trophy_grade = t.grade;
        details->group_id = t.group_id;
        details->hidden = t.hidden;
        details->has_reward = t.has_reward;
        if (t.progressive && t.target) {
            details->target.type = 1;
            details->target.value = *t.target;
        }
        CopyText(details->name, sizeof(details->name), t.name);
        CopyText(details->description, sizeof(details->description), t.description);
        CopyText(details->reward, sizeof(details->reward), t.reward);
    }
    if (data != nullptr) {
        std::memset(data, 0, sizeof(*data));
        data->trophy_id = t.id;
        data->unlocked = unlocked;
        if (const auto ts = s.timestamps.find(t.id); ts != s.timestamps.end()) data->timestamp_tick = ts->second;
        if (t.progressive && t.target) {
            data->progress.type = 1;
            const auto p = s.progress.find(t.id);
            data->progress.value = unlocked ? *t.target : (p != s.progress.end() ? p->second : 0);
        }
    }
}

// Resolves a registered context; on success fills the package and unlock snapshot.
int Resolve(int context, int handle, rt::trophy::Package* p, rt::trophy::UnlockState* s) {
    Context ctx{};
    {
        auto& lib = Lib();
        std::lock_guard lock(lib.mutex);
        const auto it = lib.contexts.find(context);
        if (it == lib.contexts.end()) return kInvalidContext;
        if (lib.handles.count(handle) == 0) return kInvalidHandle;
        if (!it->second.registered) return kNotRegistered;
        ctx = it->second;
    }
    return rt::trophy::Snapshot(ctx.user, ctx.label, p, s) ? 0 : kNotRegistered;
}

// TrophyStore listener: hand a fresh unlock to the guest's unlock callback with the context registered for
// that user / service label (nothing to call when the title registered no context or no callback).
void OnUnlock(int user, std::uint32_t label, int trophy_id) {
    std::uint64_t fn = 0, userdata = 0;
    int context = -1;
    {
        auto& lib = Lib();
        std::lock_guard lock(lib.mutex);
        for (const auto& [id, ctx] : lib.contexts) {
            if (ctx.registered && ctx.user == user && ctx.label == label) {
                context = id;
                break;
            }
        }
        fn = lib.callback;
        userdata = lib.userdata;
    }
    if (fn == 0 || context < 0) return;
    rt::guest::Call("sceNpTrophy2 unlock callback", fn,
                    {static_cast<std::uint64_t>(static_cast<std::uint32_t>(context)),
                     static_cast<std::uint64_t>(static_cast<std::uint32_t>(trophy_id)), userdata});
}

}  // namespace

extern "C" {

int APS5_VABI sceNpTrophy2CreateContext(int* context, int user_id, std::uint32_t service_label, std::uint64_t options) {
    if (context == nullptr || options != 0) return kInvalidArgument;
    if (user_id < 0) return kInvalidUserId;
    if (user_id != USER_SERVICE_INITIAL_USER_ID) return kUserNotFound;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    for (const auto& [id, ctx] : lib.contexts) {
        if (ctx.user == user_id && ctx.label == service_label) return kContextAlreadyExists;
    }
    if (lib.contexts.size() >= kMaxContexts) return kContextExceedsMax;
    const int id = lib.next_context++;
    lib.contexts.emplace(id, Context{user_id, service_label, false});
    *context = id;
    return 0;
}

int APS5_VABI sceNpTrophy2DestroyContext(int context) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    return lib.contexts.erase(context) != 0 ? 0 : kInvalidContext;
}

int APS5_VABI sceNpTrophy2CreateHandle(int* handle) {
    if (handle == nullptr) return kInvalidArgument;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    const int id = lib.next_handle++;
    lib.handles.insert(id);
    *handle = id;
    return 0;
}

int APS5_VABI sceNpTrophy2DestroyHandle(int handle) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    return lib.handles.erase(handle) != 0 ? 0 : kInvalidHandle;
}

int APS5_VABI sceNpTrophy2RegisterContext(int context, int handle, std::uint64_t options) {
    Context ctx{};
    {
        auto& lib = Lib();
        std::lock_guard lock(lib.mutex);
        const auto it = lib.contexts.find(context);
        if (it == lib.contexts.end()) return kInvalidContext;
        if (lib.handles.count(handle) == 0) return kInvalidHandle;
        if (options != 0) return kInvalidArgument;
        if (it->second.registered) return kAlreadyRegistered;
        ctx = it->second;
    }
    switch (rt::trophy::Open(ctx.user, ctx.label)) {
    case rt::trophy::PackageStatus::NotFound: return kTitleConfNotInstalled;
    case rt::trophy::PackageStatus::Broken: return kUcpFileBroken;
    case rt::trophy::PackageStatus::Ok: break;
    }
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    const auto it = lib.contexts.find(context);
    if (it == lib.contexts.end()) return kInvalidContext;   // destroyed concurrently
    if (it->second.registered) return kAlreadyRegistered;
    it->second.registered = true;
    return 0;
}

int APS5_VABI sceNpTrophy2GetGameInfo(int context, int handle, GameDetails* details, GameData* data) {
    if (details == nullptr && data == nullptr) return kInvalidArgument;
    rt::trophy::Package p;
    rt::trophy::UnlockState s;
    if (const int error = Resolve(context, handle, &p, &s); error != 0) return error;
    if (details != nullptr) std::memset(details, 0, sizeof(*details));
    if (data != nullptr) std::memset(data, 0, sizeof(*data));
    FillCounts(Count(p, s, nullptr), details, data);
    if (details != nullptr) {
        details->num_groups = static_cast<std::uint32_t>(p.groups.size());
        CopyText(details->title, sizeof(details->title), p.title);
    }
    return 0;
}

int APS5_VABI sceNpTrophy2GetGroupInfo(int context, int handle, int group_id, GroupDetails* details, GroupData* data) {
    if (details == nullptr && data == nullptr) return kInvalidArgument;
    rt::trophy::Package p;
    rt::trophy::UnlockState s;
    if (const int error = Resolve(context, handle, &p, &s); error != 0) return error;
    if (p.groups.count(group_id) == 0) return kInvalidGroupId;
    FillGroup(p, s, group_id, details, data);
    return 0;
}

int APS5_VABI sceNpTrophy2GetGroupInfoArray(int context, int handle, std::uint32_t offset, std::uint32_t limit,
                                            GroupDetails* details, GroupData* data, std::uint32_t* count) {
    if (count == nullptr || (details == nullptr && data == nullptr)) return kInvalidArgument;
    rt::trophy::Package p;
    rt::trophy::UnlockState s;
    if (const int error = Resolve(context, handle, &p, &s); error != 0) return error;
    auto it = p.groups.begin();
    std::advance(it, std::min<std::size_t>(offset, p.groups.size()));
    std::uint32_t n = 0;
    for (; it != p.groups.end() && n < limit; ++it, ++n) {
        FillGroup(p, s, it->first, details != nullptr ? &details[n] : nullptr, data != nullptr ? &data[n] : nullptr);
    }
    *count = n;
    return 0;
}

int APS5_VABI sceNpTrophy2GetTrophyInfo(int context, int handle, int trophy_id, Details* details, Data* data) {
    if (details == nullptr && data == nullptr) return kInvalidArgument;
    rt::trophy::Package p;
    rt::trophy::UnlockState s;
    if (const int error = Resolve(context, handle, &p, &s); error != 0) return error;
    const auto t = p.trophies.find(trophy_id);
    if (t == p.trophies.end()) return kInvalidTrophyId;
    FillTrophy(t->second, s, details, data);
    return 0;
}

int APS5_VABI sceNpTrophy2GetTrophyInfoArray(int context, int handle, std::uint32_t offset, std::uint32_t limit,
                                             Details* details, Data* data, std::uint32_t* count) {
    if (count == nullptr || (details == nullptr && data == nullptr)) return kInvalidArgument;
    rt::trophy::Package p;
    rt::trophy::UnlockState s;
    if (const int error = Resolve(context, handle, &p, &s); error != 0) return error;
    auto it = p.trophies.begin();
    std::advance(it, std::min<std::size_t>(offset, p.trophies.size()));
    std::uint32_t n = 0;
    for (; it != p.trophies.end() && n < limit; ++it, ++n) {
        FillTrophy(it->second, s, details != nullptr ? &details[n] : nullptr, data != nullptr ? &data[n] : nullptr);
    }
    *count = n;
    return 0;
}

int APS5_VABI sceNpTrophy2RegisterUnlockCallback(void* callback, void* userdata) {
    if (callback == nullptr) return kInvalidArgument;
    auto& lib = Lib();
    {
        std::lock_guard lock(lib.mutex);
        lib.callback = reinterpret_cast<std::uintptr_t>(callback);
        lib.userdata = reinterpret_cast<std::uintptr_t>(userdata);
    }
    rt::trophy::SetUnlockListener(&OnUnlock);
    return 0;
}

int APS5_VABI sceNpTrophy2UnregisterUnlockCallback() {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    lib.callback = 0;
    lib.userdata = 0;
    return 0;
}

// Host-only (tests): drop every context, handle and callback.
void NpTrophy2ResetForTests_nid_no_patch() {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    lib.contexts.clear();
    lib.handles.clear();
    lib.next_context = 1;
    lib.next_handle = 1;
    lib.callback = 0;
    lib.userdata = 0;
}

}  // extern "C"

APS5_EXPORT("Bagshr7OQ6Q", sceNpTrophy2CreateContext);
APS5_EXPORT("sysY2FHYff4", sceNpTrophy2DestroyContext);
APS5_EXPORT("Gz1rmUZpROM", sceNpTrophy2CreateHandle);
APS5_EXPORT("d8P11CI40KE", sceNpTrophy2DestroyHandle);
APS5_EXPORT("bIDov3wBu5Q", sceNpTrophy2RegisterContext);
APS5_EXPORT("4IzqhhUQ3nk", sceNpTrophy2GetGameInfo);
APS5_EXPORT("DoZWauG8mu0", sceNpTrophy2GetGroupInfo);
APS5_EXPORT("+PDSI6WgPRc", sceNpTrophy2GetGroupInfoArray);
APS5_EXPORT("EwNylPdWUTM", sceNpTrophy2GetTrophyInfo);
APS5_EXPORT("y3zHpdZO6ME", sceNpTrophy2GetTrophyInfoArray);
APS5_EXPORT("sUXGfNMalIo", sceNpTrophy2RegisterUnlockCallback);
APS5_EXPORT("wVqxM58sIKs", sceNpTrophy2UnregisterUnlockCallback);
