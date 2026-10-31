// Local trophy store of the native runtime (offline console: trophies are earned and kept on this machine,
// nothing is synchronised with PSN).
//
// Trophy definitions come from the game's own package: /app0/sce_sys/trophy2/trophyNN.ucp (NN = NP service
// label, two digits) and, for stat-driven trophies, /app0/sce_sys/uds/udsNN.ucp. Both are the plaintext
// container KytyPS5 reads (src/common/trophies.cpp @16a7fe6): big-endian header magic 0xB228C60A, version 1,
// total size, entry count, TOC offset; 0x40-byte TOC entries {name[0x20], offset, length}. The trophy package
// holds tropconf.json and tropmeta_<locale>.json; the UDS package stats_definition.json and
// stats_extraction.json.
//
// Unlocks are kept per (user, service label) in
//   <host root>/<TITLE_ID>/trophies_<user>_<label>.json
// where the host root is ~/Library/Application Support/KytyNative/Trophies on macOS ($XDG_DATA_HOME or
// ~/.local/share/KytyNative/Trophies elsewhere), or what the launcher/tests set with SetHostRoot. The record is
// Kyty's format ({"unlockedTrophies":[ids], "unlockedAt":{"id":SceRtcTick}}) plus "progress" for progressive
// trophies; it is written atomically (temporary file + rename) after every change.
//
// Unlock paths (what the console's trophy service does for a PS5 title, which reports through UDS):
//   * UDS event "_UnlockTrophy" {"_trophy_id"}                       -> unlock (not platinum, not progressive)
//   * UDS event "_UpdateTrophyProgress" {"_trophy_id","_trophy_progress"} -> progress; unlock at the target
//   * any other UDS event whose integer properties feed a "latest" stat that a trophy's unlockCondition
//     compares against its target (udsNN.ucp rules; Kyty's FindUdsTrophies subset)
// The event and property names are the ones the Silent Hill eboot posts (UTF-16 literals "_UnlockTrophy",
// "_UpdateTrophyProgress", "_trophy_id", "_trophy_progress" in its OnlineSubsystemPS5 code).
// When every trophy naming a platinum is unlocked the platinum unlocks with the same timestamp.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace rt::trophy {

// Kyty's grade numbering (tropconf "grade" letter P/G/S/B -> 1..4), which is SceNpTrophy2Grade.
enum Grade : int { kPlatinum = 1, kGold = 2, kSilver = 3, kBronze = 4 };

enum class Comparison { None, GreaterEqual, Greater, LessEqual, Less };

struct Trophy {
    int id = 0;
    int group_id = -1;       // -1: base game
    int platinum_id = -1;    // platinum this trophy counts towards
    int grade = 0;
    bool hidden = false;
    bool has_reward = false;
    bool progressive = false;
    std::optional<std::uint64_t> target;
    std::optional<std::uint64_t> uds_stat_id;
    Comparison comparison = Comparison::None;
    std::string name, description, reward;
};

struct UdsRule {
    std::uint64_t stat_id = 0;
    std::string input;   // event property name ("$.<input>" in stats_extraction.json)
    bool is_uint32 = false;
};

struct Package {
    std::string title;
    std::map<int, std::string> groups;   // always has the base group -1 (title name)
    std::map<int, Trophy> trophies;
    std::map<std::string, std::vector<UdsRule>> event_rules;
};

enum class PackageStatus { Ok, NotFound, Broken };

// Parses a trophyNN.ucp image. `language` is the console language number (SYSTEM_SERVICE_PARAM_LANG_*);
// texts come from tropmeta_<locale>.json, falling back to the package's defaultLanguage.
PackageStatus ParseTrophyPackage(const std::vector<std::uint8_t>& image, int language, Package* out);
// Parses a udsNN.ucp image into event -> stat rules (direct "latest" uint32/uint64 stats only).
std::map<std::string, std::vector<UdsRule>> ParseUdsPackage(const std::vector<std::uint8_t>& image);

// Integer property of a UDS event, with the setter it came from.
struct UdsInteger {
    enum class Kind { Int32, UInt32, Int64, UInt64 } kind;
    std::uint64_t bits;   // two's complement for the signed kinds
};
using UdsIntegers = std::map<std::string, UdsInteger>;

struct UnlockState {
    std::vector<int> unlocked;                   // sorted
    std::map<int, std::uint64_t> timestamps;     // SceRtcTick (µs since 0001-01-01 UTC)
    std::map<int, std::uint64_t> progress;
    bool IsUnlocked(int id) const;
};

// Host directory for the unlock records (see above); an empty path restores the default.
void SetHostRoot(const std::filesystem::path& root);
std::filesystem::path HostRoot();

// Loads (once per process) the title's package for `service_label` and the user's unlock record.
// Returns NotFound when the game ships no trophyNN.ucp, Broken when it does not parse.
PackageStatus Open(int user_id, std::uint32_t service_label);

// Snapshot accessors for libSceNpTrophy2; false if Open has not succeeded for this key.
bool Snapshot(int user_id, std::uint32_t service_label, Package* package, UnlockState* state);

// UDS hook (libSceNpUniversalDataSystem PostEvent on a registered context). Returns false when a trophy
// event is malformed (missing / negative "_trophy_id" or "_trophy_progress"); the caller answers
// SCE_NP_UNIVERSAL_DATA_SYSTEM_ERROR_INVALID_ARGUMENT. Unknown trophy ids are ignored, as on Kyty.
// Newly earned trophies are reported to the registered sceNpTrophy2 unlock callback after the store lock is
// released, on the calling (guest) thread.
bool PostUdsEvent(int user_id, std::uint32_t service_label, const std::string& name, const UdsIntegers& ints);

// Unlock listener installed by libSceNpTrophy2 (context lookup + guest callback). Called without the store
// lock held, once per newly earned trophy, in unlock order (the platinum last).
using UnlockListener = void (*)(int user_id, std::uint32_t service_label, int trophy_id);
void SetUnlockListener(UnlockListener listener);

// Test hook: forget every loaded package and unlock record (the files on disk stay).
void ResetForTests();

}  // namespace rt::trophy
