// libSceSaveData host-side helpers (not guest exports).
#pragma once

#include <filesystem>

namespace rt::savedata {
// The conventional host directory for save data, for the launcher's default `savedata` config value:
// macOS ~/Library/Application Support/KytyNative/SaveData; elsewhere $XDG_DATA_HOME (or ~/.local/share)
// /KytyNative/SaveData. Empty if HOME is not set.
std::filesystem::path DefaultHostRoot();
}  // namespace rt::savedata
