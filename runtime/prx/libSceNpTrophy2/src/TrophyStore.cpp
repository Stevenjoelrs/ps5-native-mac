// See TrophyStore.hpp. Package and rule parsing follow KytyPS5 src/common/trophies.cpp @16a7fe6 (GPL-2.0),
// re-implemented on the runtime's own JSON reader; unlock bookkeeping follows Kyty's RecordTrophyUnlock in
// src/libs/libTrophy.cpp, plus progress events (_UpdateTrophyProgress), which Kyty does not handle.
#include "prx/libSceNpTrophy2/TrophyStore.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>

#include "prx/libSceNpTrophy2/src/MiniJson.hpp"
#include "prx/libSceSystemService/SystemService.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/AppMetadata/include/AppMetadata.hpp"

extern "C" int APS5_VABI sceSystemServiceParamGetInt(int paramId, int* value);

namespace rt::trophy {
namespace fs = std::filesystem;
namespace {

constexpr std::uint64_t kUnixEpochTick = 62135596800000000ULL;   // SceRtcTick of 1970-01-01 (Kyty)
constexpr std::uint64_t kMaxTick = 315537897599999999ULL;        // 9999-12-31 23:59:59.999999
constexpr std::size_t kMaxPackageSize = std::size_t{1} << 30;
constexpr std::size_t kMaxRecordSize = std::size_t{1} << 20;

using Files = std::map<std::string, std::pair<std::size_t, std::size_t>>;   // name -> (offset, length)

std::uint64_t ReadBe(const std::vector<std::uint8_t>& d, std::size_t at, std::size_t n) {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < n; ++i) v = (v << 8) | d[at + i];
    return v;
}

bool ReadContainer(const std::vector<std::uint8_t>& d, Files* files) {
    if (d.size() < 0x40 || d.size() > kMaxPackageSize || ReadBe(d, 0, 4) != 0xB228C60Au || ReadBe(d, 4, 4) != 1) {
        return false;
    }
    const std::uint64_t size = ReadBe(d, 8, 8);
    const std::uint64_t count = ReadBe(d, 0x10, 4);
    const std::uint64_t toc = ReadBe(d, 0x14, 4);
    if (size < 0x40 || size > d.size() || count > 4096 || toc > size || 0x20 + count * 0x40 > size - toc) return false;
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::size_t entry = static_cast<std::size_t>(toc + 0x20 + i * 0x40);
        const char* name = reinterpret_cast<const char*>(d.data() + entry);
        const std::size_t len = static_cast<std::size_t>(std::find(name, name + 0x20, '\0') - name);
        const std::uint64_t offset = ReadBe(d, entry + 0x20, 8);
        const std::uint64_t length = ReadBe(d, entry + 0x28, 8);
        if (offset > size || length > size - offset) return false;
        files->emplace(std::string(name, len), std::make_pair(static_cast<std::size_t>(offset), static_cast<std::size_t>(length)));
    }
    return true;
}

std::optional<json::Value> ReadJson(const std::vector<std::uint8_t>& d, const Files& files, const std::string& name) {
    const auto it = files.find(name);
    if (it == files.end()) return std::nullopt;
    return json::Parse(std::string_view(reinterpret_cast<const char*>(d.data()) + it->second.first, it->second.second));
}

// Trophy / group id: a non-negative int from a number or a decimal string (Kyty ReadId); -1 otherwise.
int ReadId(const json::Value& v) {
    const auto n = v.AsUnsigned();
    return n && *n <= 0x7FFFFFFF ? static_cast<int>(*n) : -1;
}

bool IsTrue(const json::Value* v) { return v != nullptr && v->IsBool() && v->boolean; }

// Console language number -> tropmeta locale (Kyty's table: SYSTEM_SERVICE_PARAM_LANG_* order).
constexpr std::array<const char*, 30> kLocales = {
    "ja-JP", "en-US", "fr-FR", "es-ES", "de-DE", "it-IT", "nl-NL", "pt-PT", "ru-RU", "ko-KR",
    "zh-Hant", "zh-Hans", "fi-FI", "sv-SE", "da-DK", "no-NO", "pl-PL", "pt-BR", "en-GB", "tr-TR",
    "es-419", "ar-AE", "fr-CA", "cs-CZ", "hu-HU", "el-GR", "ro-RO", "th-TH", "vi-VN", "id-ID"};

std::vector<std::uint8_t> ReadFile(const fs::path& path, std::size_t limit, bool* found) {
    *found = false;
    std::error_code error;
    if (path.empty() || !fs::is_regular_file(path, error)) return {};
    const auto size = fs::file_size(path, error);
    *found = true;
    if (error || size > limit) return {};
    std::ifstream in(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) return {};
    return bytes;
}

struct Key {
    int user;
    std::uint32_t label;
    bool operator<(const Key& o) const { return user != o.user ? user < o.user : label < o.label; }
};

struct Title {
    Package package;
    UnlockState state;
    fs::path record;
};

struct Store {
    std::mutex mutex;
    fs::path root;   // empty: default
    std::map<Key, Title> titles;
    UnlockListener listener = nullptr;
};

Store& GetStore() {
    static Store store;
    return store;
}

fs::path DefaultRoot() {
    const char* home = std::getenv("HOME");
#if defined(__APPLE__)
    if (home == nullptr || home[0] == '\0') return {};
    return fs::path(home) / "Library" / "Application Support" / "KytyNative" / "Trophies";
#else
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg != nullptr && xdg[0] == '/') return fs::path(xdg) / "KytyNative" / "Trophies";
    if (home == nullptr || home[0] == '\0') return {};
    return fs::path(home) / ".local" / "share" / "KytyNative" / "Trophies";
#endif
}

std::string OwnTitleId() {
    const AppTitleId own = GetAppTitleId_nid_postfix();
    const auto* end = static_cast<const char*>(std::memchr(own.value, '\0', sizeof(own.value)));
    std::string id(own.value, end ? static_cast<std::size_t>(end - own.value) : sizeof(own.value));
    // Only [A-Za-z0-9_-]: the id becomes a host directory name.
    const bool safe = !id.empty() && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
    return safe ? id : std::string();
}

std::string TwoDigits(std::uint32_t label) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02u", label);
    return buf;
}

UnlockState LoadRecord(const fs::path& path) {
    UnlockState state;
    bool found = false;
    const auto bytes = ReadFile(path, kMaxRecordSize, &found);
    if (bytes.empty()) return state;
    const auto doc = json::Parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    if (!doc || !doc->IsObject()) return state;
    std::set<int> unlocked;
    if (const auto* list = doc->Find("unlockedTrophies"); list != nullptr && list->IsArray()) {
        for (const auto& v : list->items) {
            if (const int id = ReadId(v); id >= 0) unlocked.insert(id);
        }
    }
    state.unlocked.assign(unlocked.begin(), unlocked.end());
    if (const auto* at = doc->Find("unlockedAt"); at != nullptr && at->IsObject()) {
        for (const auto& [k, v] : at->members) {
            json::Value key;
            key.type = json::Value::Type::String;
            key.text = k;
            const int id = ReadId(key);
            const auto tick = v.AsUnsigned();
            if (id >= 0 && unlocked.count(id) != 0 && tick && *tick >= kUnixEpochTick && *tick <= kMaxTick) state.timestamps.emplace(id, *tick);
        }
    }
    if (const auto* progress = doc->Find("progress"); progress != nullptr && progress->IsObject()) {
        for (const auto& [k, v] : progress->members) {
            json::Value key;
            key.type = json::Value::Type::String;
            key.text = k;
            const int id = ReadId(key);
            if (const auto value = v.AsUnsigned(); id >= 0 && value) state.progress.emplace(id, *value);
        }
    }
    return state;
}

bool SaveRecord(const Title& title) {
    if (title.record.empty()) return false;
    std::error_code error;
    fs::create_directories(title.record.parent_path(), error);
    if (error) return false;
    std::string text = "{\"title\":" + json::Quote(title.package.title) + ",\"unlockedTrophies\":[";
    for (std::size_t i = 0; i < title.state.unlocked.size(); ++i) text += (i ? "," : "") + std::to_string(title.state.unlocked[i]);
    text += "],\"unlockedAt\":{";
    bool first = true;
    for (const auto& [id, tick] : title.state.timestamps) {
        text += (first ? "\"" : ",\"") + std::to_string(id) + "\":" + std::to_string(tick);
        first = false;
    }
    text += "},\"progress\":{";
    first = true;
    for (const auto& [id, value] : title.state.progress) {
        text += (first ? "\"" : ",\"") + std::to_string(id) + "\":" + std::to_string(value);
        first = false;
    }
    text += "}}\n";
    fs::path temporary = title.record;
    temporary += ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out.write(text.data(), static_cast<std::streamsize>(text.size())) || !out.flush()) {
            fs::remove(temporary, error);
            return false;
        }
    }
    fs::rename(temporary, title.record, error);
    if (error) {
        fs::remove(temporary, error);
        return false;
    }
    return true;
}

std::uint64_t NowTick() {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return kUnixEpochTick + static_cast<std::uint64_t>(us);
}

// Unlocks `id` (and the platinum it completes). Caller holds the store lock. Appends the earned ids.
void Unlock(Title& title, int id, bool from_progress_or_stat, std::vector<int>* earned) {
    const auto found = title.package.trophies.find(id);
    if (found == title.package.trophies.end()) return;   // unknown id: ignored (Kyty)
    const Trophy& trophy = found->second;
    // A platinum is never unlocked directly; a progressive trophy only through its progress / stat.
    if (trophy.grade == kPlatinum || (!from_progress_or_stat && trophy.progressive) || title.state.IsUnlocked(id)) return;
    const std::uint64_t tick = NowTick();
    auto insert = [&](int tid) {
        title.state.unlocked.insert(std::upper_bound(title.state.unlocked.begin(), title.state.unlocked.end(), tid), tid);
        title.state.timestamps[tid] = tick;
        earned->push_back(tid);
    };
    insert(id);
    const int platinum = trophy.platinum_id;
    if (platinum >= 0 && title.package.trophies.count(platinum) != 0 && !title.state.IsUnlocked(platinum)) {
        const bool complete = std::all_of(title.package.trophies.begin(), title.package.trophies.end(), [&](const auto& e) {
            return e.second.platinum_id != platinum || title.state.IsUnlocked(e.first);
        });
        if (complete) insert(platinum);
    }
}

bool Compare(Comparison c, std::uint64_t value, std::uint64_t target) {
    switch (c) {
    case Comparison::GreaterEqual: return value >= target;
    case Comparison::Greater: return value > target;
    case Comparison::LessEqual: return value <= target;
    case Comparison::Less: return value < target;
    case Comparison::None: break;
    }
    return false;
}

// Integer property as a non-negative value; nullopt if missing or negative.
std::optional<std::uint64_t> NonNegative(const UdsIntegers& ints, const char* key) {
    const auto it = ints.find(key);
    if (it == ints.end()) return std::nullopt;
    const UdsInteger& v = it->second;
    switch (v.kind) {
    case UdsInteger::Kind::Int32: {
        const auto s = static_cast<std::int32_t>(static_cast<std::uint32_t>(v.bits));
        return s < 0 ? std::nullopt : std::optional<std::uint64_t>(static_cast<std::uint64_t>(s));
    }
    case UdsInteger::Kind::Int64: {
        const auto s = static_cast<std::int64_t>(v.bits);
        return s < 0 ? std::nullopt : std::optional<std::uint64_t>(static_cast<std::uint64_t>(s));
    }
    case UdsInteger::Kind::UInt32: return v.bits & 0xFFFFFFFFu;
    case UdsInteger::Kind::UInt64: return v.bits;
    }
    return std::nullopt;
}

}  // namespace

bool UnlockState::IsUnlocked(int id) const { return std::binary_search(unlocked.begin(), unlocked.end(), id); }

PackageStatus ParseTrophyPackage(const std::vector<std::uint8_t>& image, int language, Package* out) {
    Files files;
    if (!ReadContainer(image, &files)) return PackageStatus::Broken;
    const auto conf = ReadJson(image, files, "tropconf.json");
    if (!conf || !conf->IsObject()) return PackageStatus::Broken;
    const auto* trophies = conf->Find("trophies");
    const auto* default_language = conf->Find("defaultLanguage");
    if (trophies == nullptr || !trophies->IsArray() || trophies->items.size() > 1000 || default_language == nullptr || !default_language->IsString()) {
        return PackageStatus::Broken;
    }
    const char* locale = language >= 0 && static_cast<std::size_t>(language) < kLocales.size() ? kLocales[static_cast<std::size_t>(language)] : "en-US";
    auto meta = ReadJson(image, files, std::string("tropmeta_") + locale + ".json");
    if (!meta) meta = ReadJson(image, files, "tropmeta_" + default_language->text + ".json");
    if (!meta || !meta->IsObject()) return PackageStatus::Broken;
    const auto* texts = meta->Find("metadata");
    const auto* title_meta = texts ? texts->Find("titleMetadata") : nullptr;
    const auto* title_name = title_meta ? title_meta->Find("name") : nullptr;
    const auto* trophy_meta = texts ? texts->Find("trophyMetadata") : nullptr;
    if (title_name == nullptr || !title_name->IsString() || trophy_meta == nullptr || !trophy_meta->IsArray()) return PackageStatus::Broken;

    Package package;
    package.title = title_name->text;
    package.groups.emplace(-1, package.title);
    for (const auto& def : trophies->items) {
        const auto* id = def.Find("id");
        const auto* grade = def.Find("grade");
        if (id == nullptr || grade == nullptr || !grade->IsString() || grade->text.size() != 1) return PackageStatus::Broken;
        Trophy trophy;
        trophy.id = ReadId(*id);
        const auto grade_index = std::string_view("PGSB").find(grade->text[0]);
        if (trophy.id < 0 || grade_index == std::string_view::npos) return PackageStatus::Broken;
        trophy.grade = static_cast<int>(grade_index) + 1;
        if (const auto* group = def.Find("groupId")) {
            trophy.group_id = ReadId(*group);
            if (trophy.group_id < 0) return PackageStatus::Broken;
        }
        if (const auto* platinum = def.Find("platinumTrophyId")) trophy.platinum_id = ReadId(*platinum);
        trophy.hidden = IsTrue(def.Find("hidden"));
        trophy.has_reward = IsTrue(def.Find("hasReward"));
        if (const auto* cond = def.Find("unlockCondition"); cond != nullptr && cond->IsObject()) {
            trophy.progressive = IsTrue(cond->Find("progressive"));
            if (const auto* stat = cond->Find("udsStatId")) {
                trophy.uds_stat_id = stat->AsUnsigned();
                if (!trophy.uds_stat_id) return PackageStatus::Broken;
            }
            if (const auto* target = cond->Find("targetValue")) trophy.target = target->AsUnsigned();
            if (const auto* cmp = cond->Find("comparator"); cmp != nullptr && cmp->IsString()) {
                if (cmp->text == "ge") trophy.comparison = Comparison::GreaterEqual;
                else if (cmp->text == "gt") trophy.comparison = Comparison::Greater;
                else if (cmp->text == "le") trophy.comparison = Comparison::LessEqual;
                else if (cmp->text == "lt") trophy.comparison = Comparison::Less;
            }
        }
        package.groups.try_emplace(trophy.group_id);
        const int tid = trophy.id;
        if (package.groups.size() > 50 || !package.trophies.emplace(tid, std::move(trophy)).second) return PackageStatus::Broken;
    }
    if (const auto* groups = texts->Find("groupMetadata"); groups != nullptr && groups->IsArray()) {
        for (const auto& g : groups->items) {
            const auto* gid = g.Find("id");
            const auto* name = g.Find("name");
            if (gid == nullptr || name == nullptr || !name->IsString()) continue;
            if (const auto it = package.groups.find(ReadId(*gid)); it != package.groups.end()) it->second = name->text;
        }
    }
    for (const auto& t : trophy_meta->items) {
        const auto* tid = t.Find("id");
        if (tid == nullptr) continue;
        const auto it = package.trophies.find(ReadId(*tid));
        if (it == package.trophies.end()) continue;
        if (const auto* v = t.Find("name"); v != nullptr && v->IsString()) it->second.name = v->text;
        if (const auto* v = t.Find("detail"); v != nullptr && v->IsString()) it->second.description = v->text;
        if (const auto* v = t.Find("reward"); v != nullptr && v->IsString()) it->second.reward = v->text;
    }
    *out = std::move(package);
    return PackageStatus::Ok;
}

std::map<std::string, std::vector<UdsRule>> ParseUdsPackage(const std::vector<std::uint8_t>& image) {
    std::map<std::string, std::vector<UdsRule>> events;
    Files files;
    if (!ReadContainer(image, &files)) return events;
    const auto defs = ReadJson(image, files, "stats_definition.json");
    const auto extraction = ReadJson(image, files, "stats_extraction.json");
    const auto* def_array = defs ? defs->Find("statDefinitionArray") : nullptr;
    const auto* rule_array = extraction ? extraction->Find("statsExtractionRuleArray") : nullptr;
    if (def_array == nullptr || !def_array->IsArray() || rule_array == nullptr || !rule_array->IsArray()) return events;
    // Only direct unsigned "latest" stats with the full value range are evaluated (Kyty LoadUdsRules):
    // aggregated or filtered stats need server-side UDS state.
    std::map<std::uint64_t, bool> stats;   // stat id -> is_uint32
    for (const auto& d : def_array->items) {
        const auto* sid = d.Find("statId");
        const auto* agg = d.Find("aggregation");
        const auto* type = d.Find("dataType");
        if (sid == nullptr || agg == nullptr || !agg->IsString() || agg->text != "latest" || type == nullptr || !type->IsString()) continue;
        const auto id = sid->AsUnsigned();
        if (!id || (type->text != "uint64" && type->text != "uint32")) continue;
        const std::uint64_t maximum = type->text == "uint32" ? 0xFFFFFFFFull : ~0ull;
        if (const auto* mn = d.Find("minValue"); mn != nullptr && mn->AsUnsigned() != std::optional<std::uint64_t>(0)) continue;
        if (const auto* mx = d.Find("maxValue"); mx != nullptr && mx->AsUnsigned() != std::optional<std::uint64_t>(maximum)) continue;
        stats.emplace(*id, type->text == "uint32");
    }
    for (const auto& r : rule_array->items) {
        const auto* cond = r.Find("condition");
        const auto* action = r.Find("action");
        if (cond == nullptr || !cond->IsObject() || cond->members.size() != 1 || action == nullptr || !action->IsObject()) continue;
        const auto* event = cond->Find("eventName");
        const auto* input = action->Find("input");
        const auto* output = action->Find("output");
        const auto* sid = output ? output->Find("statId") : nullptr;
        if (event == nullptr || !event->IsString() || input == nullptr || !input->IsString() || sid == nullptr) continue;
        const auto id = sid->AsUnsigned();
        const std::string& in = input->text;
        if (!id || stats.count(*id) == 0 || in.size() <= 2 || in.compare(0, 2, "$.") != 0 ||
            in.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_", 2) != std::string::npos) {
            continue;
        }
        events[event->text].push_back(UdsRule{*id, in.substr(2), stats.at(*id)});
    }
    return events;
}

void SetHostRoot(const fs::path& root) {
    auto& store = GetStore();
    std::lock_guard lock(store.mutex);
    store.root = root;
}

fs::path HostRoot() {
    auto& store = GetStore();
    std::lock_guard lock(store.mutex);
    return store.root.empty() ? DefaultRoot() : store.root;
}

PackageStatus Open(int user_id, std::uint32_t service_label) {
    auto& store = GetStore();
    std::lock_guard lock(store.mutex);
    const Key key{user_id, service_label};
    if (store.titles.count(key) != 0) return PackageStatus::Ok;
    const std::string nn = TwoDigits(service_label);
    bool found = false;
    const auto image = ReadFile(ResolvePath_nid_no_patch(("/app0/sce_sys/trophy2/trophy" + nn + ".ucp").c_str()), kMaxPackageSize, &found);
    if (!found) return PackageStatus::NotFound;
    int language = SYSTEM_SERVICE_PARAM_LANG_ENGLISH_US;
    if (sceSystemServiceParamGetInt(SYSTEM_SERVICE_PARAM_ID_LANG, &language) != 0) language = SYSTEM_SERVICE_PARAM_LANG_ENGLISH_US;
    Title title;
    if (ParseTrophyPackage(image, language, &title.package) != PackageStatus::Ok) return PackageStatus::Broken;
    bool uds_found = false;
    const auto uds = ReadFile(ResolvePath_nid_no_patch(("/app0/sce_sys/uds/uds" + nn + ".ucp").c_str()), kMaxPackageSize, &uds_found);
    if (!uds.empty()) title.package.event_rules = ParseUdsPackage(uds);
    const fs::path root = store.root.empty() ? DefaultRoot() : store.root;
    const std::string title_id = OwnTitleId();
    if (!root.empty() && !title_id.empty()) {
        title.record = root / title_id / ("trophies_" + std::to_string(user_id) + "_" + std::to_string(service_label) + ".json");
        title.state = LoadRecord(title.record);
        // Drop ids the package does not define (a record from another build of the title).
        auto& u = title.state.unlocked;
        u.erase(std::remove_if(u.begin(), u.end(), [&](int id) { return title.package.trophies.count(id) == 0; }), u.end());
    }
    store.titles.emplace(key, std::move(title));
    return PackageStatus::Ok;
}

bool Snapshot(int user_id, std::uint32_t service_label, Package* package, UnlockState* state) {
    auto& store = GetStore();
    std::lock_guard lock(store.mutex);
    const auto it = store.titles.find(Key{user_id, service_label});
    if (it == store.titles.end()) return false;
    if (package != nullptr) *package = it->second.package;
    if (state != nullptr) *state = it->second.state;
    return true;
}

bool PostUdsEvent(int user_id, std::uint32_t service_label, const std::string& name, const UdsIntegers& ints) {
    const bool unlock_event = name == "_UnlockTrophy";
    const bool progress_event = name == "_UpdateTrophyProgress";
    std::optional<std::uint64_t> trophy_id;
    std::optional<std::uint64_t> progress;
    if (unlock_event || progress_event) {
        trophy_id = NonNegative(ints, "_trophy_id");
        if (!trophy_id || *trophy_id > 0x7FFFFFFF) return false;
        if (progress_event) {
            progress = NonNegative(ints, "_trophy_progress");
            if (!progress) return false;
        }
    }
    if (Open(user_id, service_label) != PackageStatus::Ok) return true;   // title has no trophies: nothing to record

    auto& store = GetStore();
    std::vector<int> earned;
    UnlockListener listener = nullptr;
    {
        std::lock_guard lock(store.mutex);
        Title& title = store.titles.at(Key{user_id, service_label});
        bool changed = false;
        if (unlock_event) {
            Unlock(title, static_cast<int>(*trophy_id), false, &earned);
        } else if (progress_event) {
            const int id = static_cast<int>(*trophy_id);
            const auto t = title.package.trophies.find(id);
            if (t != title.package.trophies.end() && t->second.progressive && t->second.target && !title.state.IsUnlocked(id)) {
                // Progress never goes backwards; reaching the target unlocks.
                auto& stored = title.state.progress[id];
                if (*progress > stored) {
                    stored = std::min(*progress, *t->second.target);
                    changed = true;
                }
                if (stored >= *t->second.target) Unlock(title, id, true, &earned);
            }
        } else if (const auto rules = title.package.event_rules.find(name); rules != title.package.event_rules.end()) {
            for (const auto& [id, trophy] : title.package.trophies) {
                if (trophy.grade == kPlatinum || !trophy.uds_stat_id || !trophy.target || title.state.IsUnlocked(id)) continue;
                for (const auto& rule : rules->second) {
                    const auto value = ints.find(rule.input);
                    if (rule.stat_id != *trophy.uds_stat_id || value == ints.end()) continue;
                    const bool kind_ok = rule.is_uint32 ? value->second.kind == UdsInteger::Kind::UInt32 : value->second.kind == UdsInteger::Kind::UInt64;
                    if (!kind_ok) continue;
                    if (Compare(trophy.comparison, value->second.bits, *trophy.target)) {
                        Unlock(title, id, true, &earned);
                        break;
                    }
                }
            }
        }
        if (changed || !earned.empty()) SaveRecord(title);
        listener = store.listener;
    }
    if (listener != nullptr) {
        for (const int id : earned) listener(user_id, service_label, id);
    }
    return true;
}

void SetUnlockListener(UnlockListener listener) {
    auto& store = GetStore();
    std::lock_guard lock(store.mutex);
    store.listener = listener;
}

void ResetForTests() {
    auto& store = GetStore();
    std::lock_guard lock(store.mutex);
    store.titles.clear();
}

}  // namespace rt::trophy
