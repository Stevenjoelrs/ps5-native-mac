// libSceNpTrophy2 + trophy store: synthetic trophy/UDS packages in the guest app0 (never game data).
#include "minitest.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "guest_fs.hpp"
#include "native_bridge.hpp"
#include "prx/libSceNpTrophy2/TrophyStore.hpp"
#include "prx/libSceNpTrophy2/src/MiniJson.hpp"

namespace {

struct Progress { std::int32_t type; std::uint8_t reserved[4]; std::uint64_t value; };
struct GameDetails { std::uint32_t num_groups, num_trophies, num_platinum, num_gold, num_silver, num_bronze; char title[128]; };
struct GameData { std::uint32_t unlocked_trophies, unlocked_platinum, unlocked_gold, unlocked_silver, unlocked_bronze, progress_percentage; };
struct GroupDetails { std::int32_t group_id; std::uint32_t num_trophies, num_platinum, num_gold, num_silver, num_bronze; char title[128]; };
struct GroupData { std::int32_t group_id; std::uint32_t unlocked_trophies, unlocked_platinum, unlocked_gold, unlocked_silver, unlocked_bronze, progress_percentage; std::uint8_t reserved[4]; };
struct Details { std::int32_t trophy_id, trophy_grade, group_id; bool hidden, has_reward; std::uint8_t reserved2[2]; Progress target; char name[128]; char description[1024]; char reward[128]; };
struct Data { std::int32_t trophy_id; bool unlocked; std::uint8_t reserved[3]; Progress progress; std::uint64_t timestamp_tick; };
static_assert(sizeof(Details) == 1312 && sizeof(Data) == 32 && sizeof(GameDetails) == 152 && sizeof(GroupData) == 32);

constexpr int kUser = 0x10000000;

}  // namespace

extern "C" {
int sceNpTrophy2CreateContext(int*, int, std::uint32_t, std::uint64_t);
int sceNpTrophy2DestroyContext(int);
int sceNpTrophy2CreateHandle(int*);
int sceNpTrophy2DestroyHandle(int);
int sceNpTrophy2RegisterContext(int, int, std::uint64_t);
int sceNpTrophy2GetGameInfo(int, int, GameDetails*, GameData*);
int sceNpTrophy2GetGroupInfo(int, int, int, GroupDetails*, GroupData*);
int sceNpTrophy2GetGroupInfoArray(int, int, std::uint32_t, std::uint32_t, GroupDetails*, GroupData*, std::uint32_t*);
int sceNpTrophy2GetTrophyInfo(int, int, int, Details*, Data*);
int sceNpTrophy2GetTrophyInfoArray(int, int, std::uint32_t, std::uint32_t, Details*, Data*, std::uint32_t*);
int sceNpTrophy2RegisterUnlockCallback(void*, void*);
int sceNpTrophy2UnregisterUnlockCallback();
void NpTrophy2ResetForTests_nid_no_patch();
}

namespace {

void PutBe(std::vector<std::uint8_t>& d, std::size_t at, std::uint64_t v, int n) {
    for (int i = n - 1; i >= 0; --i, v >>= 8) d[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v);
}

// Kyty's UCP container: header (magic, version 1, size, count, toc), TOC at 0x40 (0x20 reserved, then 0x40-byte
// entries {name[0x20], offset u64, length u64}), file data after it.
std::vector<std::uint8_t> Ucp(const std::vector<std::pair<std::string, std::string>>& files) {
    const std::size_t toc = 0x40;
    std::size_t data = toc + 0x20 + files.size() * 0x40;
    std::vector<std::uint8_t> d(data);
    for (std::size_t i = 0; i < files.size(); ++i) {
        const std::size_t e = toc + 0x20 + i * 0x40;
        std::memcpy(&d[e], files[i].first.data(), files[i].first.size());
        PutBe(d, e + 0x20, d.size(), 8);
        PutBe(d, e + 0x28, files[i].second.size(), 8);
        d.insert(d.end(), files[i].second.begin(), files[i].second.end());
    }
    PutBe(d, 0, 0xB228C60Au, 4);
    PutBe(d, 4, 1, 4);
    PutBe(d, 8, d.size(), 8);
    PutBe(d, 0x10, files.size(), 4);
    PutBe(d, 0x14, toc, 4);
    return d;
}

void Write(const std::filesystem::path& p, const std::vector<std::uint8_t>& bytes) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

const char* kConf = R"({"defaultLanguage":"en-US","trophies":[
 {"id":0,"grade":"P"},
 {"id":1,"grade":"G","platinumTrophyId":0},
 {"id":"2","grade":"S","platinumTrophyId":0,"hidden":true,"groupId":"1"},
 {"id":3,"grade":"B","platinumTrophyId":0,"unlockCondition":{"progressive":true,"targetValue":10}},
 {"id":4,"grade":"B","platinumTrophyId":0,"hasReward":true,"unlockCondition":{"udsStatId":7,"targetValue":5,"comparator":"ge"}}]})";
const char* kMeta = R"({"metadata":{"titleMetadata":{"name":"Test Game \u00e9"},
 "groupMetadata":[{"id":1,"name":"Extra"}],
 "trophyMetadata":[{"id":0,"name":"All"},{"id":1,"name":"Gold one","detail":"Do it"},{"id":2,"name":"Secret"},
  {"id":3,"name":"Ten steps"},{"id":4,"name":"Five kills","reward":"Hat"}]}})";
const char* kStatsDef = R"({"statDefinitionArray":[{"statId":7,"aggregation":"latest","dataType":"uint32","minValue":0,"maxValue":4294967295}]})";
const char* kStatsRules = R"({"statsExtractionRuleArray":[{"condition":{"eventName":"EnemyKilled"},"action":{"input":"$.count","output":{"statId":7}}}]})";

void InstallPackages() {
    const auto& fs = prxtest::EnsureGuestFs();
    Write(fs.app0 / "sce_sys/trophy2/trophy00.ucp", Ucp({{"tropconf.json", kConf}, {"tropmeta_en-US.json", kMeta}}));
    Write(fs.app0 / "sce_sys/uds/uds00.ucp", Ucp({{"stats_definition.json", kStatsDef}, {"stats_extraction.json", kStatsRules}}));
    Write(fs.app0 / "sce_sys/trophy2/trophy01.ucp", std::vector<std::uint8_t>(80, 0x5A));   // broken
    rt::trophy::SetHostRoot(fs.root / "trophy-store");
}

struct Seen { int context, trophy; void* userdata; };
std::vector<Seen> g_seen;
// Native-bridge "guest" function: the bridge calls every guest address with six integer arguments.
std::uint64_t OnUnlock(std::uint64_t context, std::uint64_t trophy, std::uint64_t userdata, std::uint64_t, std::uint64_t, std::uint64_t) {
    g_seen.push_back({static_cast<int>(context), static_cast<int>(trophy), reinterpret_cast<void*>(userdata)});
    return 0;
}

rt::trophy::UdsIntegers Ints(std::initializer_list<std::pair<const char*, rt::trophy::UdsInteger>> list) {
    rt::trophy::UdsIntegers out;
    for (const auto& [k, v] : list) out.emplace(k, v);
    return out;
}
rt::trophy::UdsInteger I32(std::int32_t v) { return {rt::trophy::UdsInteger::Kind::Int32, static_cast<std::uint32_t>(v)}; }
rt::trophy::UdsInteger U32(std::uint32_t v) { return {rt::trophy::UdsInteger::Kind::UInt32, v}; }

}  // namespace

TEST(nptrophy2_json_reader) {
    namespace json = rt::trophy::json;
    const auto v = json::Parse(R"( {"a":[1,"x\u00e9\ud83d\ude00",true,null],"b":{"c":-0.5e+2}} )");
    CHECK(v && v->IsObject());
    CHECK(v->Find("a")->items.size() == 4);
    CHECK(v->Find("a")->items[1].text == "x\xC3\xA9\xF0\x9F\x98\x80");
    CHECK(v->Find("a")->items[0].AsUnsigned() == std::optional<std::uint64_t>(1));
    CHECK(!v->Find("b")->Find("c")->AsUnsigned());
    CHECK(!json::Parse("{\"a\":1,}"));
    CHECK(!json::Parse("[1] x"));
    CHECK(!json::Parse("\"\\ud800\""));
    CHECK(!json::Parse(std::string(100, '[') + std::string(100, ']')));
    CHECK(json::Quote("a\"\n") == "\"a\\\"\\u000a\"");
}

TEST(nptrophy2_contexts_and_info) {
    InstallPackages();
    rt::trophy::ResetForTests();
    NpTrophy2ResetForTests_nid_no_patch();
    int ctx = 0, h = 0;
    CHECK(sceNpTrophy2CreateContext(nullptr, kUser, 0, 0) == static_cast<int>(0x80553904));
    CHECK(sceNpTrophy2CreateContext(&ctx, kUser, 0, 1) == static_cast<int>(0x80553904));
    CHECK(sceNpTrophy2CreateContext(&ctx, -1, 0, 0) == static_cast<int>(0x8055391D));
    CHECK(sceNpTrophy2CreateContext(&ctx, kUser + 1, 0, 0) == static_cast<int>(0x80553917));
    CHECK(sceNpTrophy2CreateContext(&ctx, kUser, 0, 0) == 0);
    int dup = 0;
    CHECK(sceNpTrophy2CreateContext(&dup, kUser, 0, 0) == static_cast<int>(0x80553910));
    CHECK(sceNpTrophy2CreateHandle(nullptr) == static_cast<int>(0x80553904));
    CHECK(sceNpTrophy2CreateHandle(&h) == 0);
    CHECK(sceNpTrophy2RegisterContext(ctx + 100, h, 0) == static_cast<int>(0x80553909));
    CHECK(sceNpTrophy2RegisterContext(ctx, h + 100, 0) == static_cast<int>(0x80553908));
    GameDetails gd{};
    CHECK(sceNpTrophy2GetGameInfo(ctx, h, &gd, nullptr) == static_cast<int>(0x80553920));
    CHECK(sceNpTrophy2RegisterContext(ctx, h, 0) == 0);
    CHECK(sceNpTrophy2RegisterContext(ctx, h, 0) == static_cast<int>(0x80553921));

    CHECK(sceNpTrophy2GetGameInfo(ctx, h, nullptr, nullptr) == static_cast<int>(0x80553904));
    GameData gdata{};
    CHECK(sceNpTrophy2GetGameInfo(ctx, h, &gd, &gdata) == 0);
    CHECK(gd.num_groups == 2 && gd.num_trophies == 5 && gd.num_platinum == 1 && gd.num_gold == 1 && gd.num_silver == 1 && gd.num_bronze == 2);
    CHECK(std::strcmp(gd.title, "Test Game \xC3\xA9") == 0);
    CHECK(gdata.unlocked_trophies == 0 && gdata.progress_percentage == 0);

    GroupDetails grp{};
    GroupData grpd{};
    CHECK(sceNpTrophy2GetGroupInfo(ctx, h, 1, &grp, &grpd) == 0);
    CHECK(grp.group_id == 1 && grp.num_trophies == 1 && grp.num_silver == 1 && std::strcmp(grp.title, "Extra") == 0);
    CHECK(sceNpTrophy2GetGroupInfo(ctx, h, 9, &grp, nullptr) == static_cast<int>(0x8055390B));
    GroupDetails groups[4]{};
    std::uint32_t n = 0;
    CHECK(sceNpTrophy2GetGroupInfoArray(ctx, h, 0, 4, groups, nullptr, &n) == 0 && n == 2);
    CHECK(groups[0].group_id == -1 && groups[0].num_trophies == 4 && groups[1].group_id == 1);

    Details details[8]{};
    Data data[8]{};
    CHECK(sceNpTrophy2GetTrophyInfoArray(ctx, h, 0, 8, details, data, nullptr) == static_cast<int>(0x80553904));
    CHECK(sceNpTrophy2GetTrophyInfoArray(ctx, h, 0, 8, details, data, &n) == 0 && n == 5);
    CHECK(details[0].trophy_grade == 1 && std::strcmp(details[1].name, "Gold one") == 0 && std::strcmp(details[1].description, "Do it") == 0);
    CHECK(details[2].hidden && details[2].group_id == 1 && details[4].has_reward && std::strcmp(details[4].reward, "Hat") == 0);
    CHECK(details[3].target.type == 1 && details[3].target.value == 10);
    CHECK(!data[1].unlocked && data[1].timestamp_tick == 0);
    CHECK(sceNpTrophy2GetTrophyInfoArray(ctx, h, 3, 8, details, data, &n) == 0 && n == 2 && details[0].trophy_id == 3);
    CHECK(sceNpTrophy2GetTrophyInfo(ctx, h, 42, details, nullptr) == static_cast<int>(0x8055390A));

    // Packages: missing -> TITLE_CONF_NOT_INSTALLED, unparsable -> UCP_FILE_BROKEN.
    int c5 = 0, c1 = 0;
    CHECK(sceNpTrophy2CreateContext(&c5, kUser, 5, 0) == 0);
    CHECK(sceNpTrophy2RegisterContext(c5, h, 0) == static_cast<int>(0x8055391E));
    CHECK(sceNpTrophy2CreateContext(&c1, kUser, 1, 0) == 0);
    CHECK(sceNpTrophy2RegisterContext(c1, h, 0) == static_cast<int>(0x8055398A));
    CHECK(sceNpTrophy2DestroyContext(c5) == 0 && sceNpTrophy2DestroyContext(c1) == 0);
    CHECK(sceNpTrophy2DestroyContext(c1) == static_cast<int>(0x80553909));
    CHECK(sceNpTrophy2DestroyHandle(h) == 0);
    CHECK(sceNpTrophy2DestroyHandle(h) == static_cast<int>(0x80553908));
    CHECK(sceNpTrophy2DestroyContext(ctx) == 0);
}

TEST(nptrophy2_unlocks_persist_and_call_back) {
    prxtest::EnsureNativeBridge();
    InstallPackages();
    const auto& fs = prxtest::EnsureGuestFs();
    std::filesystem::remove_all(fs.root / "trophy-store");
    rt::trophy::ResetForTests();
    NpTrophy2ResetForTests_nid_no_patch();
    g_seen.clear();
    int ctx = 0, h = 0;
    CHECK(sceNpTrophy2CreateContext(&ctx, kUser, 0, 0) == 0 && sceNpTrophy2CreateHandle(&h) == 0);
    CHECK(sceNpTrophy2RegisterContext(ctx, h, 0) == 0);
    CHECK(sceNpTrophy2RegisterUnlockCallback(nullptr, nullptr) == static_cast<int>(0x80553904));
    int marker = 0;
    CHECK(sceNpTrophy2RegisterUnlockCallback(reinterpret_cast<void*>(&OnUnlock), &marker) == 0);

    // Malformed trophy events.
    CHECK(!rt::trophy::PostUdsEvent(kUser, 0, "_UnlockTrophy", {}));
    CHECK(!rt::trophy::PostUdsEvent(kUser, 0, "_UnlockTrophy", Ints({{"_trophy_id", I32(-3)}})));
    CHECK(!rt::trophy::PostUdsEvent(kUser, 0, "_UpdateTrophyProgress", Ints({{"_trophy_id", I32(3)}})));

    // Plain unlock; platinum and progressive trophies cannot be unlocked directly; unknown ids are ignored.
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "_UnlockTrophy", Ints({{"_trophy_id", I32(1)}})));
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "_UnlockTrophy", Ints({{"_trophy_id", I32(0)}})));
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "_UnlockTrophy", Ints({{"_trophy_id", I32(3)}})));
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "_UnlockTrophy", Ints({{"_trophy_id", I32(77)}})));
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "_UnlockTrophy", Ints({{"_trophy_id", I32(1)}})));   // again: no-op
    CHECK(g_seen.size() == 1 && g_seen[0].context == ctx && g_seen[0].trophy == 1 && g_seen[0].userdata == &marker);

    Data d{};
    CHECK(sceNpTrophy2GetTrophyInfo(ctx, h, 1, nullptr, &d) == 0 && d.unlocked && d.timestamp_tick > 62135596800000000ULL);

    // Progress: kept monotonic, unlocks at the target.
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "_UpdateTrophyProgress", Ints({{"_trophy_id", I32(3)}, {"_trophy_progress", I32(4)}})));
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "_UpdateTrophyProgress", Ints({{"_trophy_id", I32(3)}, {"_trophy_progress", I32(2)}})));
    CHECK(sceNpTrophy2GetTrophyInfo(ctx, h, 3, nullptr, &d) == 0 && !d.unlocked && d.progress.type == 1 && d.progress.value == 4);
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "_UpdateTrophyProgress", Ints({{"_trophy_id", I32(3)}, {"_trophy_progress", I32(12)}})));
    CHECK(sceNpTrophy2GetTrophyInfo(ctx, h, 3, nullptr, &d) == 0 && d.unlocked && d.progress.value == 10);

    // Stat rule from uds00.ucp: EnemyKilled.count (uint32) >= 5 unlocks trophy 4; wrong integer kind does not.
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "EnemyKilled", Ints({{"count", I32(9)}})));
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "EnemyKilled", Ints({{"count", U32(4)}})));
    CHECK(sceNpTrophy2GetTrophyInfo(ctx, h, 4, nullptr, &d) == 0 && !d.unlocked);
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "EnemyKilled", Ints({{"count", U32(5)}})));
    CHECK(sceNpTrophy2GetTrophyInfo(ctx, h, 4, nullptr, &d) == 0 && d.unlocked);

    // The last trophy completes the platinum: both reported, platinum last, same tick.
    g_seen.clear();
    CHECK(rt::trophy::PostUdsEvent(kUser, 0, "_UnlockTrophy", Ints({{"_trophy_id", I32(2)}})));
    CHECK(g_seen.size() == 2 && g_seen[0].trophy == 2 && g_seen[1].trophy == 0);
    Data p{}, s{};
    CHECK(sceNpTrophy2GetTrophyInfo(ctx, h, 0, nullptr, &p) == 0 && sceNpTrophy2GetTrophyInfo(ctx, h, 2, nullptr, &s) == 0);
    CHECK(p.unlocked && p.timestamp_tick == s.timestamp_tick);
    GameData gdata{};
    CHECK(sceNpTrophy2GetGameInfo(ctx, h, nullptr, &gdata) == 0);
    CHECK(gdata.unlocked_trophies == 5 && gdata.unlocked_platinum == 1 && gdata.progress_percentage == 100);

    // Persisted record: Kyty's format under <root>/<TITLE_ID>/trophies_<user>_<label>.json; reloads.
    const auto record = fs.root / "trophy-store" / "TEST00000" / ("trophies_" + std::to_string(kUser) + "_0.json");
    CHECK(std::filesystem::is_regular_file(record));
    std::ifstream in(record);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto doc = rt::trophy::json::Parse(text);
    CHECK(doc && doc->Find("unlockedTrophies") && doc->Find("unlockedTrophies")->items.size() == 5);
    CHECK(doc->Find("progress")->Find("3")->AsUnsigned() == std::optional<std::uint64_t>(10));
    rt::trophy::ResetForTests();
    rt::trophy::UnlockState state;
    CHECK(rt::trophy::Open(kUser, 0) == rt::trophy::PackageStatus::Ok);
    CHECK(rt::trophy::Snapshot(kUser, 0, nullptr, &state));
    CHECK(state.unlocked == std::vector<int>({0, 1, 2, 3, 4}) && state.timestamps.at(0) == p.timestamp_tick);

    // No callback after unregistering; events for a title without trophies are accepted and dropped.
    CHECK(sceNpTrophy2UnregisterUnlockCallback() == 0);
    g_seen.clear();
    CHECK(rt::trophy::PostUdsEvent(kUser, 5, "_UnlockTrophy", Ints({{"_trophy_id", I32(1)}})));
    CHECK(g_seen.empty());
    CHECK(sceNpTrophy2DestroyHandle(h) == 0 && sceNpTrophy2DestroyContext(ctx) == 0);
}

// The title's path: libSceNpUniversalDataSystem events on a registered UDS context reach the trophy store.
struct UdsEvent;
struct UdsObject;
struct UdsInit { std::size_t size, pool_size; };
extern "C" {
int NpUniversalDataSystemInitialize_nid_postfix(const UdsInit*);
int NpUniversalDataSystemCreateContext_nid_postfix(int*, int, std::uint32_t, std::uint64_t);
int NpUniversalDataSystemRegisterContext_nid_postfix(int, int, std::uint64_t);
int NpUniversalDataSystemCreateEvent_nid_postfix(const char*, const UdsObject*, UdsEvent**, UdsObject**);
int NpUniversalDataSystemEventPropertyObjectSetInt32_nid_postfix(UdsObject*, const char*, std::int32_t);
int NpUniversalDataSystemEventPropertyObjectSetString_nid_postfix(UdsObject*, const char*, const char*);
int NpUniversalDataSystemPostEvent_nid_postfix(int, int, const void*, std::uint64_t);
int NpUniversalDataSystemDestroyEvent_nid_postfix(UdsEvent*);
int NpUniversalDataSystemTerminate_nid_postfix();
}

TEST(nptrophy2_unlock_through_uds_post_event) {
    prxtest::EnsureNativeBridge();
    InstallPackages();
    const auto& fs = prxtest::EnsureGuestFs();
    std::filesystem::remove_all(fs.root / "trophy-store");
    rt::trophy::ResetForTests();
    NpTrophy2ResetForTests_nid_no_patch();
    g_seen.clear();
    int ctx = 0, h = 0;
    CHECK(sceNpTrophy2CreateContext(&ctx, kUser, 0, 0) == 0 && sceNpTrophy2CreateHandle(&h) == 0);
    CHECK(sceNpTrophy2RegisterContext(ctx, h, 0) == 0);
    CHECK(sceNpTrophy2RegisterUnlockCallback(reinterpret_cast<void*>(&OnUnlock), nullptr) == 0);

    const UdsInit init{sizeof(UdsInit), 1 << 20};
    CHECK(NpUniversalDataSystemInitialize_nid_postfix(&init) == 0);
    int uctx = 0;
    CHECK(NpUniversalDataSystemCreateContext_nid_postfix(&uctx, kUser, 0, 0) == 0);
    CHECK(NpUniversalDataSystemRegisterContext_nid_postfix(uctx, 1, 0) == 0);
    UdsEvent* event = nullptr;
    UdsObject* props = nullptr;
    CHECK(NpUniversalDataSystemCreateEvent_nid_postfix("_UnlockTrophy", nullptr, &event, &props) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetInt32_nid_postfix(props, "_trophy_id", 1) == 0);
    CHECK(NpUniversalDataSystemPostEvent_nid_postfix(uctx, 1, event, 0) == 0);
    CHECK(NpUniversalDataSystemDestroyEvent_nid_postfix(event) == 0);
    CHECK(g_seen.size() == 1 && g_seen[0].trophy == 1 && g_seen[0].context == ctx);
    Data d{};
    CHECK(sceNpTrophy2GetTrophyInfo(ctx, h, 1, nullptr, &d) == 0 && d.unlocked);

    // A trophy event without an integer "_trophy_id" is refused with the UDS INVALID_ARGUMENT code.
    CHECK(NpUniversalDataSystemCreateEvent_nid_postfix("_UnlockTrophy", nullptr, &event, &props) == 0);
    CHECK(NpUniversalDataSystemEventPropertyObjectSetString_nid_postfix(props, "_trophy_id", "2") == 0);
    CHECK(NpUniversalDataSystemPostEvent_nid_postfix(uctx, 1, event, 0) == static_cast<int>(0x80553102));
    CHECK(NpUniversalDataSystemDestroyEvent_nid_postfix(event) == 0);
    CHECK(sceNpTrophy2GetTrophyInfo(ctx, h, 2, nullptr, &d) == 0 && !d.unlocked);

    CHECK(NpUniversalDataSystemTerminate_nid_postfix() == 0);
    CHECK(sceNpTrophy2UnregisterUnlockCallback() == 0);
    CHECK(sceNpTrophy2DestroyHandle(h) == 0 && sceNpTrophy2DestroyContext(ctx) == 0);
}
