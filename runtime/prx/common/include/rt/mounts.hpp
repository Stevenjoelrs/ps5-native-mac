// Guest filesystem mounts for the native Mac runtime (workstream PRX-PORT, item PX-FILE).
//
// The PS5 title sees a FreeBSD namespace with mount points; on the Mac every guest path resolves through
// this mount table and nothing else (no "run directory" root as in AnyPS5, so a guest path can never reach
// an arbitrary host file):
//   /app0      the user's extracted game directory, READ-ONLY (writes fail with EROFS)
//   /temp0     a writable host directory for temporary data (also reachable as /temp)
//   /download0 optional writable host directory
//   /savedata0… added at runtime by libSceSaveData (AddPathAlias_nid_no_patch) below `savedata`
// Paths outside every mount resolve to ENOENT. Host directories come only from the runtime config (a file
// the launcher passes, or rt::mounts::Apply called by the launcher); nothing is hard-coded.
//
// Config file format: one `key = value` per line, `#` comments, blank lines ignored; relative values are
// relative to the config file's directory. Keys: app0 (required), savedata (required), temp (required),
// download0 (optional). Unknown keys and duplicates are errors (loud, std::runtime_error with the line).
#pragma once

#include <filesystem>
#include <string_view>

namespace rt::mounts {

struct Config {
    std::filesystem::path app0;       // extracted game directory (must exist, must be a directory)
    std::filesystem::path savedata;   // host root of save data (created if missing)
    std::filesystem::path temp;       // host directory of /temp0 (created if missing)
    std::filesystem::path download0;  // optional (created if set and missing)
};

// Parses config text; `base` resolves relative values. Throws std::runtime_error naming the line.
Config Parse(std::string_view text, const std::filesystem::path& base);
// Reads and parses a config file. Throws std::runtime_error.
Config LoadFile(const std::filesystem::path& file);
// Validates (app0 is an existing directory), creates the writable directories, and installs the mounts
// (replacing any previous ones). Throws std::runtime_error on an invalid config.
void Apply(const Config& config);
// The applied config; throws std::runtime_error if Apply has not run (any guest path use before the launcher
// configured the mounts is a startup-order bug, never silently defaulted).
const Config& Current();
bool Configured();

}  // namespace rt::mounts
