// libSceSaveData (module libSceSaveData_native): file-backed save data for the native Mac runtime.
//
// Ported from AnyPS5 core/libs/prx/libSceSaveData.native/Export.cpp + SaveData.hpp and
// libSceSaveData/SaveDataFile.hpp (GPL-2.0, commit 5507642). Port changes:
//  * Host location. AnyPS5 keeps saves in "_sd" below the process working directory. Here every save lives
//    below the runtime config's `savedata` root (rt::mounts, the launcher's config; on the Mac the launcher
//    points it at ~/Library/Application Support/<app>/SaveData, see rt::savedata::DefaultHostRoot), one
//    directory per user and title, as on the console:
//        <savedata>/<user_id>/<TITLEID>/<dir_name>/...          the save itself (mounted as /savedataN)
//        <savedata>/<user_id>/<TITLEID>/<dir_name>.param        SaveDataParam (sceSaveDataSetParam/GetParam)
//        <savedata>/<user_id>/<TITLEID>/<dir_name>.blocks       the size in blocks the title created it with
//        <savedata>/<user_id>/<TITLEID>/<dir_name>.icon0.png    sceSaveDataSaveIcon / LoadIcon
//        <savedata>/<user_id>/<TITLEID>/_memory/slot<n>.bin     save-data memory (SetupSaveDataMemory2 etc.)
//    A title id passed in a search / delete condition selects that title's directory (AnyPS5 only ever
//    answered for the running title).
//  * Invalid arguments return SCE_SAVE_DATA_ERROR_PARAMETER (0x809F0000) as the console does; AnyPS5 threw
//    std::runtime_error, which a guest frame cannot see.
//  * Icons are stored and loaded (AnyPS5 accepted and dropped them).
//  * A mount with SCE_SAVE_DATA_MOUNT_MODE_RDONLY fails writes: the alias is still added through
//    AddPathAlias (the mount table has no per-alias read-only flag yet), so read-only is enforced only by the
//    title's own discipline - tracked as an open item P-SAVEDATA-RDONLY.
//  * Transactions (CreateTransactionResource / Prepare / Commit): every write already goes straight to the
//    host file system, so a commit has nothing left to flush; resources are real ids that are validated
//    (an unknown resource is SCE_SAVE_DATA_ERROR_PARAMETER).
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/AppMetadata/include/AppMetadata.hpp"
#include "SceTypes.hpp"
#include "rt/mounts.hpp"
#include "prx/libSceSaveData/SaveData.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;

// SDK error table (0x809F0000 + code).
constexpr int SAVE_DATA_OK = 0;
constexpr int SAVE_DATA_ERROR_PARAMETER = static_cast<int>(0x809F0000);
constexpr int SAVE_DATA_ERROR_NOT_INITIALIZED = static_cast<int>(0x809F0001);
constexpr int SAVE_DATA_ERROR_BUSY = static_cast<int>(0x809F0003);
constexpr int SAVE_DATA_ERROR_NOT_MOUNTED = static_cast<int>(0x809F0004);
constexpr int SAVE_DATA_ERROR_EXISTS = static_cast<int>(0x809F0007);
constexpr int SAVE_DATA_ERROR_NOT_FOUND = static_cast<int>(0x809F0008);
constexpr int SAVE_DATA_ERROR_INTERNAL = static_cast<int>(0x809F000B);
constexpr int SAVE_DATA_ERROR_MOUNT_FULL = static_cast<int>(0x809F000C);
constexpr int SAVE_DATA_ERROR_MEMORY_NOT_READY = static_cast<int>(0x809F0012);
constexpr int SAVE_DATA_ERROR_INVALID_ICON = static_cast<int>(0x809F0024);

constexpr std::uint32_t MOUNT_MODE_RDONLY = 1;
constexpr std::uint32_t MOUNT_MODE_RDWR = 2;
constexpr std::uint32_t MOUNT_MODE_CREATE = 4;
constexpr std::uint32_t MOUNT_MODE_DESTRUCT_OFF = 8;
constexpr std::uint32_t MOUNT_MODE_COPY_ICON = 16;
constexpr std::uint32_t MOUNT_MODE_CREATE2 = 32;
constexpr std::uint32_t MOUNT_MODE_KNOWN = MOUNT_MODE_RDONLY | MOUNT_MODE_RDWR | MOUNT_MODE_CREATE |
                                           MOUNT_MODE_DESTRUCT_OFF | MOUNT_MODE_COPY_ICON | MOUNT_MODE_CREATE2;
constexpr std::uint32_t MOUNT_STATUS_CREATED = 1;

constexpr std::uint64_t BLOCKS_MIN = 48;  // PS5 title System save requests 48 blocks (1.5 MiB).
constexpr std::uint64_t BLOCKS_MAX = 32768;
constexpr std::uint64_t BLOCK_BYTES = 32768;

constexpr std::uint32_t PARAM_TYPE_ALL = 0;
constexpr std::uint32_t PARAM_TYPE_TITLE = 1;
constexpr std::uint32_t PARAM_TYPE_SUB_TITLE = 2;
constexpr std::uint32_t PARAM_TYPE_DETAIL = 3;
constexpr std::uint32_t PARAM_TYPE_USER_PARAM = 4;
constexpr std::uint32_t PARAM_TYPE_MTIME = 5;

constexpr std::uint32_t SORT_KEY_USER_PARAM = 1;  // 0 = dir name (the default order)
constexpr std::uint32_t SORT_KEY_BLOCKS = 2;
constexpr std::uint32_t SORT_KEY_MTIME = 3;
constexpr std::uint32_t SORT_KEY_FREE_BLOCKS = 5;
constexpr std::uint32_t SORT_ORDER_DESCENT = 1;

constexpr std::uint32_t EVENT_TYPE_BACKUP = 2;
constexpr std::size_t MOUNT_SLOTS = 16;
constexpr std::size_t MEMORY_MAX_SIZE = 32u * 1024u * 1024u;
constexpr std::size_t ICON_MAX_SIZE = 4u * 1024u * 1024u;

struct MountSlot {
    bool used = false;
    bool readOnly = false;
    std::string mountPoint;
    fs::path realPath;
};

std::mutex g_mutex;  // guards everything below
std::array<MountSlot, MOUNT_SLOTS> g_slots;
int g_initializations = 0;
std::deque<SaveDataEvent> g_events;
std::set<std::int32_t> g_transactions;
std::int32_t g_nextTransaction = 1;
float g_convertProgress = 0.0f;

int TraceResult(const char* name, int result) {
    if (std::getenv("APS5_TRACE_SAVEDATA") != nullptr) {
        std::fprintf(stderr, "[savedata] %s -> 0x%08x\n", name, static_cast<unsigned>(result));
    }
    return result;
}

// ---- names and host paths ----

bool DirNameOf(const SceSaveDataDirName* name, std::string* out) {
    if (name == nullptr) return false;
    const auto* end = static_cast<const char*>(std::memchr(name->data, '\0', sizeof(name->data)));
    if (end == nullptr) return false;
    std::string dir(name->data, static_cast<std::size_t>(end - name->data));
    // The SDK allows [A-Za-z0-9_-]; reject anything that could leave the title's directory.
    if (dir.empty() || dir == "." || dir == ".." || dir.find_first_of("/\\:") != std::string::npos) return false;
    if (dir.front() == '_') return false;  // reserved for the runtime's own entries (_memory)
    *out = std::move(dir);
    return true;
}

// The title id names a host directory, so it must be a plain name: the SDK's ids are letters and digits
// ("PPSA10112"). A condition that names another title with anything else (a "../" in a guest buffer) would
// otherwise reach outside the savedata root - and sceSaveDataDelete removes what it finds (REVIEW_MEDIA S3).
bool PlainTitleId(const std::string& id) {
    return !id.empty() && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    });
}

// false: an id that is not a plain name (SCE_SAVE_DATA_ERROR_PARAMETER for the caller).
bool TitleIdOf(const SceSaveDataTitleId* titleId, std::string* out) {
    if (titleId != nullptr && titleId->data[0] != '\0') {
        const auto* end = static_cast<const char*>(std::memchr(titleId->data, '\0', sizeof(titleId->data)));
        *out = std::string(titleId->data, end ? static_cast<std::size_t>(end - titleId->data) : sizeof(titleId->data));
    } else {
        const AppTitleId own = GetAppTitleId_nid_postfix();
        const auto* end = static_cast<const char*>(std::memchr(own.value, '\0', sizeof(own.value)));
        *out = std::string(own.value, end ? static_cast<std::size_t>(end - own.value) : sizeof(own.value));
    }
    return PlainTitleId(*out);
}

// The running title's own id (from param.json: trusted, still checked the same way).
std::string OwnTitleId() {
    std::string id;
    if (!TitleIdOf(nullptr, &id)) return "UNKNOWN00";
    return id;
}

fs::path TitleRoot(std::int32_t userId, const std::string& titleId) {
    return rt::mounts::Current().savedata / std::to_string(userId) / titleId;
}

fs::path Sidecar(const fs::path& save, const char* suffix) {
    fs::path p = save;
    p += suffix;
    return p;
}

fs::path MemoryPath(std::int32_t userId, std::uint32_t slot, const char* ext) {
    return TitleRoot(userId, OwnTitleId()) / "_memory" / ("slot" + std::to_string(slot) + "." + ext);
}

// ---- small file helpers ----

// Write to a temporary file then rename over the target, so an interrupted write never leaves a torn file.
bool ReplaceFile(const fs::path& path, const void* data, std::size_t size) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    if (error) return false;
    fs::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        if (!file) return false;
        if (size != 0) file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        file.flush();
        if (!file) {
            file.close();
            fs::remove(temporary, error);
            return false;
        }
    }
    fs::rename(temporary, path, error);
    if (error) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return false;
    }
    return true;
}

bool ReadFile(const fs::path& path, std::vector<char>& out) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    file.seekg(0, std::ios::end);
    const auto size = static_cast<std::size_t>(file.tellg());
    file.seekg(0);
    out.resize(size);
    if (size != 0) file.read(out.data(), static_cast<std::streamsize>(size));
    return static_cast<bool>(file);
}

bool RegularFileSize(const fs::path& path, std::size_t* size) {
    std::error_code error;
    if (!fs::is_regular_file(path, error)) return false;
    const auto bytes = fs::file_size(path, error);
    if (error) return false;
    *size = static_cast<std::size_t>(bytes);
    return true;
}

// ---- SaveDataParam sidecar ----

// Reads a param file; false if absent or of the wrong size (a foreign/torn file is treated as absent).
bool ReadParamFile(const fs::path& path, SaveDataParam* param) {
    std::vector<char> bytes;
    if (!ReadFile(path, bytes) || bytes.size() != sizeof(SaveDataParam)) return false;
    std::memcpy(param, bytes.data(), sizeof(SaveDataParam));
    return true;
}

SaveDataParam LoadParam(const fs::path& save) {
    SaveDataParam param{};
    ReadParamFile(Sidecar(save, ".param"), &param);
    if (param.mtime == 0) {
        std::error_code error;
        const auto written = fs::last_write_time(save, error);
        if (!error) {
            const auto system = fs::file_time_type::clock::to_sys(written);
            param.mtime = std::chrono::duration_cast<std::chrono::seconds>(system.time_since_epoch()).count();
        }
    }
    return param;
}

bool StoreParam(const fs::path& save, const SaveDataParam& param) {
    return ReplaceFile(Sidecar(save, ".param"), &param, sizeof(param));
}

struct ParamField {
    std::size_t offset;
    std::size_t size;
    bool text;
};

bool ParamFieldOf(std::uint32_t type, ParamField* field) {
    switch (type) {
    case PARAM_TYPE_ALL: *field = {0, sizeof(SaveDataParam), false}; return true;
    case PARAM_TYPE_TITLE: *field = {offsetof(SaveDataParam, title), sizeof(SaveDataParam::title), true}; return true;
    case PARAM_TYPE_SUB_TITLE: *field = {offsetof(SaveDataParam, sub_title), sizeof(SaveDataParam::sub_title), true}; return true;
    case PARAM_TYPE_DETAIL: *field = {offsetof(SaveDataParam, detail), sizeof(SaveDataParam::detail), true}; return true;
    case PARAM_TYPE_USER_PARAM: *field = {offsetof(SaveDataParam, user_param), sizeof(SaveDataParam::user_param), false}; return true;
    case PARAM_TYPE_MTIME: *field = {offsetof(SaveDataParam, mtime), sizeof(SaveDataParam::mtime), false}; return true;
    default: return false;
    }
}

// ---- size accounting (blocks of 32 KiB) ----

std::uint64_t SaveBlocks(const fs::path& save) {
    std::ifstream file(Sidecar(save, ".blocks"));
    std::uint64_t blocks = 0;
    if (!(file >> blocks) || blocks == 0) return BLOCKS_MAX;
    return std::min(blocks, BLOCKS_MAX);
}

bool KeepSaveBlocks(const fs::path& save, std::uint64_t blocks) {
    const std::string text = std::to_string(std::min(blocks, BLOCKS_MAX)) + "\n";
    return ReplaceFile(Sidecar(save, ".blocks"), text.data(), text.size());
}

std::uint64_t UsedBlocks(const fs::path& save) {
    std::uint64_t blocks = 0;
    std::error_code error;
    for (auto it = fs::recursive_directory_iterator(save, error); !error && it != fs::recursive_directory_iterator();
         it.increment(error)) {
        if (!it->is_regular_file(error)) continue;
        const auto bytes = it->file_size(error);
        if (!error) blocks += (bytes + BLOCK_BYTES - 1) / BLOCK_BYTES;
    }
    return blocks;
}

SaveDataSearchInfo SearchInfo(const fs::path& save) {
    const auto blocks = SaveBlocks(save);
    return SaveDataSearchInfo{blocks, blocks - std::min(blocks, UsedBlocks(save)), {}};
}

// SQL-LIKE pattern of sceSaveDataDirNameSearch: '%' any run, '_' any one character.
bool DirNameMatch(const char* str, const char* pattern) {
    if (pattern == nullptr || pattern[0] == '\0') return true;
    while (*str != '\0' && *pattern != '\0') {
        if (*pattern == '%') {
            for (const char* s = str;; ++s) {
                if (DirNameMatch(s, pattern + 1)) return true;
                if (*s == '\0') break;
            }
            return false;
        }
        if (*pattern != '_' && *pattern != *str) return false;
        ++str;
        ++pattern;
    }
    while (*pattern == '%') ++pattern;
    return *str == '\0' && *pattern == '\0';
}

int FindSlot(const char* mountPoint) {
    for (std::size_t i = 0; i < MOUNT_SLOTS; ++i) {
        if (g_slots[i].used && std::strncmp(g_slots[i].mountPoint.c_str(), mountPoint, sizeof(SaveDataMountPoint::data)) == 0)
            return static_cast<int>(i);
    }
    return -1;
}

bool SlotBusy(const fs::path& save) {
    for (const auto& slot : g_slots) {
        if (!slot.used) continue;
        if (slot.realPath == save) return true;
        std::error_code error;
        if (fs::equivalent(slot.realPath, save, error)) return true;
    }
    return false;
}

int RequireInitialized() { return g_initializations > 0 ? SAVE_DATA_OK : SAVE_DATA_ERROR_NOT_INITIALIZED; }

// ---- operations (called with g_mutex held) ----

int Mount3(const SaveDataMount3* mount, SaveDataMountResult* result) {
    if (mount == nullptr || result == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    if (const int rc = RequireInitialized(); rc != SAVE_DATA_OK) return rc;
    if (std::getenv("APS5_TRACE_SAVEDATA") != nullptr) {
        const char* dir = mount->dir_name != nullptr ? mount->dir_name->data : "(null)";
        std::fprintf(stderr, "[savedata] mount3 user=%d dir=%.32s mode=0x%x blocks=%llu\n", mount->user_id, dir,
                     mount->mount_mode, static_cast<unsigned long long>(mount->blocks));
    }
    std::string dirName;
    if (!DirNameOf(mount->dir_name, &dirName)) return SAVE_DATA_ERROR_PARAMETER;
    const std::uint32_t mode = mount->mount_mode;
    const bool create = (mode & MOUNT_MODE_CREATE) != 0;
    const bool create2 = (mode & MOUNT_MODE_CREATE2) != 0;
    const bool rdonly = (mode & MOUNT_MODE_RDONLY) != 0;
    const bool rdwr = (mode & MOUNT_MODE_RDWR) != 0;
    if ((mode & ~MOUNT_MODE_KNOWN) != 0 || (create && create2) || (rdonly && rdwr) || (!rdonly && !rdwr && !create2)) return SAVE_DATA_ERROR_PARAMETER;
    // CREATE2 is also valid with RDONLY: the system-save path uses 0x21 to
    // create the save container on first boot and then mount that container
    // read-only. CREATE (0x4) still requires RDWR because it is the explicit
    // writable-create operation.
    if (create && rdonly) return SAVE_DATA_ERROR_PARAMETER;
    const fs::path save = TitleRoot(mount->user_id, OwnTitleId()) / dirName;
    if (SlotBusy(save)) return SAVE_DATA_ERROR_BUSY;
    std::error_code error;
    const bool exists = fs::is_directory(save, error);
    if (create && exists) return SAVE_DATA_ERROR_EXISTS;
    if (!create && !create2 && !exists) return SAVE_DATA_ERROR_NOT_FOUND;
    const int slot = [] {
        for (std::size_t i = 0; i < MOUNT_SLOTS; ++i)
            if (!g_slots[i].used) return static_cast<int>(i);
        return -1;
    }();
    if (slot < 0) return SAVE_DATA_ERROR_MOUNT_FULL;
    const bool created = !exists;
    // The size is only checked when the save is about to be created (an open ignores it).
    if (created && mount->blocks != 0 && (mount->blocks < BLOCKS_MIN || mount->blocks > BLOCKS_MAX)) return SAVE_DATA_ERROR_PARAMETER;
    if (created) {
        fs::create_directories(save, error);
        if (error) return SAVE_DATA_ERROR_INTERNAL;
        if (!KeepSaveBlocks(save, mount->blocks != 0 ? mount->blocks : BLOCKS_MAX)) return SAVE_DATA_ERROR_INTERNAL;
        if ((mode & MOUNT_MODE_COPY_ICON) != 0 && HasAppIcon_nid_postfix()) {
            const AppIconData icon = GetAppIconData_nid_postfix();
            ReplaceFile(Sidecar(save, ".icon0.png"), icon.bytes, icon.size);
        }
    }
    // The title sees a short mount point (16 bytes) and opens files below it; the path resolver maps it to the
    // save directory.
    const std::string mountPoint = "/savedata" + std::to_string(slot);
    AddPathAlias_nid_no_patch(mountPoint.c_str(), fs::absolute(save).string().c_str());
    g_slots[slot] = MountSlot{true, rdonly, mountPoint, save};
    std::memset(result, 0, sizeof(*result));
    std::memcpy(result->mount_point.data, mountPoint.c_str(), mountPoint.size() + 1);
    result->required_blocks = 0;
    result->mount_status = created ? MOUNT_STATUS_CREATED : 0u;
    return SAVE_DATA_OK;
}

int Umount2(const SaveDataMountPoint* mountPoint) {
    if (mountPoint == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    const int slot = FindSlot(mountPoint->data);
    if (slot < 0) return SAVE_DATA_ERROR_NOT_MOUNTED;
    RemovePathAlias_nid_no_patch(g_slots[slot].mountPoint.c_str());
    g_slots[slot] = MountSlot{};
    return SAVE_DATA_OK;
}

int Delete(const SaveDataDelete* del) {
    if (del == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    if (const int rc = RequireInitialized(); rc != SAVE_DATA_OK) return rc;
    std::string dirName;
    if (!DirNameOf(del->dir_name, &dirName)) return SAVE_DATA_ERROR_PARAMETER;
    std::string titleId;
    if (!TitleIdOf(del->title_id, &titleId)) return SAVE_DATA_ERROR_PARAMETER;
    const fs::path save = TitleRoot(del->user_id, titleId) / dirName;
    if (SlotBusy(save)) return SAVE_DATA_ERROR_BUSY;
    std::error_code error;
    if (!fs::is_directory(save, error)) return SAVE_DATA_ERROR_NOT_FOUND;
    fs::remove_all(save, error);
    if (error) return SAVE_DATA_ERROR_INTERNAL;
    for (const char* suffix : {".param", ".blocks", ".icon0.png"}) fs::remove(Sidecar(save, suffix), error);
    return SAVE_DATA_OK;
}

int DirNameSearch(const SaveDataDirNameSearchCond* cond, SaveDataDirNameSearchResult* result) {
    if (cond == nullptr || result == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    if (const int rc = RequireInitialized(); rc != SAVE_DATA_OK) return rc;
    const std::uint32_t key = cond->key;
    if ((key > SORT_KEY_MTIME && key != SORT_KEY_FREE_BLOCKS) || cond->order > SORT_ORDER_DESCENT) return SAVE_DATA_ERROR_PARAMETER;
    if (result->dir_names == nullptr && result->dir_names_num != 0) return SAVE_DATA_ERROR_PARAMETER;
    const char* pattern = nullptr;
    char patternBuffer[sizeof(SceSaveDataDirName::data) + 1]{};
    if (cond->dir_name != nullptr) {
        std::memcpy(patternBuffer, cond->dir_name->data, sizeof(cond->dir_name->data));
        pattern = patternBuffer;
    }
    std::string titleId;
    if (!TitleIdOf(cond->title_id, &titleId)) return SAVE_DATA_ERROR_PARAMETER;
    result->hit_num = 0;
    result->set_num = 0;
    const fs::path root = TitleRoot(cond->user_id, titleId);
    std::error_code error;
    if (!fs::is_directory(root, error)) return SAVE_DATA_OK;
    struct Match {
        std::string name;
        fs::path path;
        SaveDataParam param;
        SaveDataSearchInfo info;
    };
    std::vector<Match> matches;
    for (const auto& entry : fs::directory_iterator(root, error)) {
        if (!entry.is_directory(error)) continue;
        const std::string name = entry.path().filename().string();
        if (name.front() == '_' || !DirNameMatch(name.c_str(), pattern)) continue;
        matches.push_back({name, entry.path(), LoadParam(entry.path()), SearchInfo(entry.path())});
    }
    std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) { return a.name < b.name; });
    if (key == SORT_KEY_USER_PARAM) {
        std::stable_sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) { return a.param.user_param < b.param.user_param; });
    } else if (key == SORT_KEY_MTIME) {
        std::stable_sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) { return a.param.mtime < b.param.mtime; });
    } else if (key == SORT_KEY_BLOCKS) {
        std::stable_sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) { return a.info.blocks < b.info.blocks; });
    } else if (key == SORT_KEY_FREE_BLOCKS) {
        std::stable_sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) { return a.info.free_blocks < b.info.free_blocks; });
    }
    if (cond->order == SORT_ORDER_DESCENT) std::reverse(matches.begin(), matches.end());
    const auto set = static_cast<std::uint32_t>(std::min<std::size_t>(result->dir_names == nullptr ? 0 : result->dir_names_num, matches.size()));
    for (std::uint32_t i = 0; i < set; ++i) {
        std::memset(result->dir_names[i].data, 0, sizeof(result->dir_names[i].data));
        std::memcpy(result->dir_names[i].data, matches[i].name.c_str(), std::min(matches[i].name.size(), sizeof(result->dir_names[i].data) - 1));
        if (result->params != nullptr) result->params[i] = matches[i].param;
        if (result->infos != nullptr) result->infos[i] = matches[i].info;
    }
    result->hit_num = static_cast<std::uint32_t>(matches.size());
    result->set_num = set;
    return SAVE_DATA_OK;
}

int SetParam(const SaveDataMountPoint* mountPoint, std::uint32_t type, const void* buffer, std::size_t size) {
    if (mountPoint == nullptr || buffer == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    const int slot = FindSlot(mountPoint->data);
    if (slot < 0) return SAVE_DATA_ERROR_NOT_MOUNTED;
    ParamField field{};
    if (!ParamFieldOf(type, &field) || size == 0 || (!field.text && size < field.size)) return SAVE_DATA_ERROR_PARAMETER;
    SaveDataParam param = LoadParam(g_slots[slot].realPath);
    char* destination = reinterpret_cast<char*>(&param) + field.offset;
    if (field.text) {
        const std::size_t limit = std::min(size, field.size - 1);
        const auto* text = static_cast<const char*>(buffer);
        const auto* end = static_cast<const char*>(std::memchr(text, '\0', limit));
        std::memset(destination, 0, field.size);
        std::memcpy(destination, text, end != nullptr ? static_cast<std::size_t>(end - text) : limit);
    } else {
        std::memcpy(destination, buffer, field.size);
    }
    if (type != PARAM_TYPE_MTIME && type != PARAM_TYPE_ALL) param.mtime = static_cast<std::int64_t>(std::time(nullptr));
    if (type == PARAM_TYPE_ALL && param.mtime == 0) param.mtime = static_cast<std::int64_t>(std::time(nullptr));
    return StoreParam(g_slots[slot].realPath, param) ? SAVE_DATA_OK : SAVE_DATA_ERROR_INTERNAL;
}

int GetParam(const SaveDataMountPoint* mountPoint, std::uint32_t type, void* buffer, std::size_t size, std::size_t* got) {
    if (mountPoint == nullptr || buffer == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    const int slot = FindSlot(mountPoint->data);
    if (slot < 0) return SAVE_DATA_ERROR_NOT_MOUNTED;
    ParamField field{};
    if (!ParamFieldOf(type, &field) || size < field.size) return SAVE_DATA_ERROR_PARAMETER;
    const SaveDataParam param = LoadParam(g_slots[slot].realPath);
    std::memcpy(buffer, reinterpret_cast<const char*>(&param) + field.offset, field.size);
    if (got != nullptr) *got = field.size;
    return SAVE_DATA_OK;
}

bool ValidIcon(const SaveDataIcon* icon) {
    if (icon == nullptr || icon->buf == nullptr) return false;
    // A PNG signature is required (the system shows the icon in the save-data list).
    static constexpr unsigned char png[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    return icon->data_size >= sizeof(png) && icon->data_size <= ICON_MAX_SIZE && icon->data_size <= icon->buf_size &&
           std::memcmp(icon->buf, png, sizeof(png)) == 0;
}

int SaveIcon(const SaveDataMountPoint* mountPoint, const SaveDataIcon* icon) {
    if (mountPoint == nullptr || icon == nullptr || icon->buf == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    const int slot = FindSlot(mountPoint->data);
    if (slot < 0) return SAVE_DATA_ERROR_NOT_MOUNTED;
    if (g_slots[slot].readOnly) return SAVE_DATA_ERROR_PARAMETER;
    if (!ValidIcon(icon)) return SAVE_DATA_ERROR_INVALID_ICON;
    return ReplaceFile(Sidecar(g_slots[slot].realPath, ".icon0.png"), icon->buf, icon->data_size) ? SAVE_DATA_OK : SAVE_DATA_ERROR_INTERNAL;
}

int LoadIcon(const SaveDataMountPoint* mountPoint, SaveDataIcon* icon) {
    if (mountPoint == nullptr || icon == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    const int slot = FindSlot(mountPoint->data);
    if (slot < 0) return SAVE_DATA_ERROR_NOT_MOUNTED;
    std::vector<char> bytes;
    if (!ReadFile(Sidecar(g_slots[slot].realPath, ".icon0.png"), bytes)) return SAVE_DATA_ERROR_NOT_FOUND;
    if (icon->buf == nullptr || icon->buf_size < bytes.size()) return SAVE_DATA_ERROR_PARAMETER;
    std::memcpy(icon->buf, bytes.data(), bytes.size());
    icon->data_size = bytes.size();
    return SAVE_DATA_OK;
}

int GetMountInfo(const SaveDataMountPoint* mountPoint, SaveDataMountInfo* info) {
    if (mountPoint == nullptr || info == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    const int slot = FindSlot(mountPoint->data);
    if (slot < 0) return SAVE_DATA_ERROR_NOT_MOUNTED;
    std::memset(info, 0, sizeof(*info));
    const auto search = SearchInfo(g_slots[slot].realPath);
    info->blocks = search.blocks;
    info->free_blocks = search.free_blocks;
    return SAVE_DATA_OK;
}

// ---- save-data memory ----

int SetupMemory2(const SaveDataMemorySetup2* setup, SaveDataMemorySetupResult* result) {
    if (setup == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    if (const int rc = RequireInitialized(); rc != SAVE_DATA_OK) return rc;
    if (setup->memory_size == 0 || setup->memory_size > MEMORY_MAX_SIZE) return SAVE_DATA_ERROR_PARAMETER;
    const fs::path path = MemoryPath(setup->user_id, setup->slot_id, "bin");
    const fs::path paramPath = MemoryPath(setup->user_id, setup->slot_id, "param");
    std::size_t existed = 0;
    const bool have = RegularFileSize(path, &existed);
    std::size_t paramSize = 0;
    const bool needParam = setup->init_param != nullptr && (setup->option & 1u) != 0;
    if (needParam && !RegularFileSize(paramPath, &paramSize)) {
        if (!ReplaceFile(paramPath, setup->init_param, sizeof(SaveDataParam))) return SAVE_DATA_ERROR_INTERNAL;
    }
    // First run (or a larger size): extend with zeros; the existed size tells the title whether it is new.
    if (!have || existed < setup->memory_size) {
        std::vector<char> data;
        if (have && !ReadFile(path, data)) return SAVE_DATA_ERROR_INTERNAL;
        data.resize(setup->memory_size, 0);
        if (!ReplaceFile(path, data.data(), data.size())) return SAVE_DATA_ERROR_INTERNAL;
    }
    if (result != nullptr) {
        std::memset(result, 0, sizeof(*result));
        result->existed_memory_size = have ? existed : 0;
    }
    return SAVE_DATA_OK;
}

int GetMemory2(SaveDataMemoryGet2* get) {
    if (get == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    if (const int rc = RequireInitialized(); rc != SAVE_DATA_OK) return rc;
    const fs::path path = MemoryPath(get->user_id, get->slot_id, "bin");
    std::size_t size = 0;
    if (!RegularFileSize(path, &size)) return SAVE_DATA_ERROR_MEMORY_NOT_READY;
    if (const SaveDataMemoryData* d = get->data; d != nullptr && d->buf_size != 0) {
        if (d->buf == nullptr || d->offset > size || d->buf_size > size - d->offset) return SAVE_DATA_ERROR_PARAMETER;
        std::ifstream file(path, std::ios::binary);
        file.seekg(static_cast<std::streamoff>(d->offset));
        file.read(static_cast<char*>(d->buf), static_cast<std::streamsize>(d->buf_size));
        if (!file) return SAVE_DATA_ERROR_INTERNAL;
    }
    if (get->param != nullptr) {
        std::memset(get->param, 0, sizeof(SaveDataParam));
        ReadParamFile(MemoryPath(get->user_id, get->slot_id, "param"), get->param);
    }
    if (get->icon != nullptr) {
        std::vector<char> bytes;
        get->icon->data_size = 0;
        if (ReadFile(MemoryPath(get->user_id, get->slot_id, "png"), bytes) && get->icon->buf != nullptr && get->icon->buf_size >= bytes.size()) {
            std::memcpy(get->icon->buf, bytes.data(), bytes.size());
            get->icon->data_size = bytes.size();
        }
    }
    return SAVE_DATA_OK;
}

int SetMemory2(const SaveDataMemorySet2* set) {
    if (set == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    if (const int rc = RequireInitialized(); rc != SAVE_DATA_OK) return rc;
    const fs::path path = MemoryPath(set->user_id, set->slot_id, "bin");
    std::size_t size = 0;
    if (!RegularFileSize(path, &size)) return SAVE_DATA_ERROR_MEMORY_NOT_READY;
    // Validate every range first so a bad entry never leaves a partial write.
    const std::uint32_t count = set->data != nullptr ? (set->data_num != 0 ? set->data_num : 1u) : 0u;
    for (std::uint32_t i = 0; i < count; ++i) {
        const SaveDataMemoryData& d = set->data[i];
        if (d.buf_size != 0 && (d.buf == nullptr || d.offset > size || d.buf_size > size - d.offset)) return SAVE_DATA_ERROR_PARAMETER;
    }
    if (set->icon != nullptr && set->icon->data_size != 0 && !ValidIcon(set->icon)) return SAVE_DATA_ERROR_INVALID_ICON;
    if (count != 0) {
        std::vector<char> memory;
        if (!ReadFile(path, memory) || memory.size() != size) return SAVE_DATA_ERROR_INTERNAL;
        for (std::uint32_t i = 0; i < count; ++i) {
            const SaveDataMemoryData& d = set->data[i];
            if (d.buf_size != 0) std::memcpy(memory.data() + d.offset, d.buf, d.buf_size);
        }
        if (!ReplaceFile(path, memory.data(), memory.size())) return SAVE_DATA_ERROR_INTERNAL;
    }
    if (set->param != nullptr && !ReplaceFile(MemoryPath(set->user_id, set->slot_id, "param"), set->param, sizeof(SaveDataParam)))
        return SAVE_DATA_ERROR_INTERNAL;
    if (set->icon != nullptr && set->icon->data_size != 0) {
        if (!ReplaceFile(MemoryPath(set->user_id, set->slot_id, "png"), set->icon->buf, set->icon->data_size)) return SAVE_DATA_ERROR_INTERNAL;
    }
    return SAVE_DATA_OK;
}

int ConvertSave(const SaveDataConvert* param) {
    if (param == nullptr) return SAVE_DATA_ERROR_PARAMETER;
    g_convertProgress = 0.0f;
    std::string dirName;
    if (!DirNameOf(param->dir_name, &dirName)) return SAVE_DATA_ERROR_PARAMETER;
    std::error_code error;
    if (!fs::is_directory(TitleRoot(param->user_id, OwnTitleId()) / dirName, error)) return SAVE_DATA_ERROR_NOT_FOUND;
    // PS4 saves need no conversion here: they are already plain directories.
    g_convertProgress = 1.0f;
    return SAVE_DATA_OK;
}

}  // namespace

// Host-side helper for the launcher (not a guest export): the conventional host directory for save data,
// used as the default `savedata` value of the runtime config. macOS: ~/Library/Application Support/
// KytyNative/SaveData (the per-user application data location); elsewhere $XDG_DATA_HOME (or ~/.local/share)
// /KytyNative/SaveData. Empty if HOME is not set.
std::filesystem::path rt::savedata::DefaultHostRoot() {
    const char* home = std::getenv("HOME");
#if defined(__APPLE__)
    if (home == nullptr || home[0] == '\0') return {};
    return fs::path(home) / "Library" / "Application Support" / "KytyNative" / "SaveData";
#else
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg != nullptr && xdg[0] == '/') return fs::path(xdg) / "KytyNative" / "SaveData";
    if (home == nullptr || home[0] == '\0') return {};
    return fs::path(home) / ".local" / "share" / "KytyNative" / "SaveData";
#endif
}

extern "C" {

int APS5_VABI SaveDataInitialize3_nid_postfix(const void* init) {
    (void)init;  // SceSaveDataInitParams3: reserved fields only
    std::lock_guard lock(g_mutex);
    ++g_initializations;
    return TraceResult("Initialize3", SAVE_DATA_OK);
}

int APS5_VABI SaveDataTerminate_nid_postfix() {
    std::lock_guard lock(g_mutex);
    if (g_initializations == 0) return TraceResult("Terminate", SAVE_DATA_ERROR_NOT_INITIALIZED);
    if (g_initializations == 1) {
        for (const auto& slot : g_slots)
            if (slot.used) return TraceResult("Terminate", SAVE_DATA_ERROR_BUSY);
    }
    if (--g_initializations == 0) {
        g_convertProgress = 0.0f;
        g_transactions.clear();
        g_events.clear();
    }
    return TraceResult("Terminate", SAVE_DATA_OK);
}

int APS5_VABI SaveDataMount3_nid_postfix(const SaveDataMount3* mount, SaveDataMountResult* result) {
    std::lock_guard lock(g_mutex);
    return TraceResult("Mount3", Mount3(mount, result));
}

int APS5_VABI SaveDataUmount2_nid_postfix(std::uint32_t mode, const SaveDataMountPoint* mountPoint) {
    (void)mode;  // SCE_SAVE_DATA_UMOUNT_MODE_*: backup policy only
    std::lock_guard lock(g_mutex);
    return TraceResult("Umount2", Umount2(mountPoint));
}

int APS5_VABI SaveDataDelete_nid_postfix(const SaveDataDelete* del) {
    std::lock_guard lock(g_mutex);
    return TraceResult("Delete", Delete(del));
}

int APS5_VABI SaveDataDirNameSearch_nid_postfix(const SaveDataDirNameSearchCond* cond, SaveDataDirNameSearchResult* result) {
    std::lock_guard lock(g_mutex);
    return TraceResult("DirNameSearch", DirNameSearch(cond, result));
}

int APS5_VABI SaveDataDirNameSearch2_nid_postfix(const SaveDataDirNameSearchCond* cond, SaveDataDirNameSearchResult* result) {
    std::lock_guard lock(g_mutex);
    return TraceResult("DirNameSearch2", DirNameSearch(cond, result));
}

int APS5_VABI SaveDataSetParam_nid_postfix(const SaveDataMountPoint* mountPoint, std::uint32_t type, const void* buffer, std::size_t size) {
    std::lock_guard lock(g_mutex);
    return TraceResult("SetParam", SetParam(mountPoint, type, buffer, size));
}

int APS5_VABI SaveDataGetParam_nid_postfix(const SaveDataMountPoint* mountPoint, std::uint32_t type, void* buffer, std::size_t size, std::size_t* got) {
    std::lock_guard lock(g_mutex);
    return TraceResult("GetParam", GetParam(mountPoint, type, buffer, size, got));
}

int APS5_VABI SaveDataSaveIcon_nid_postfix(const SaveDataMountPoint* mountPoint, const SaveDataIcon* icon) {
    std::lock_guard lock(g_mutex);
    return TraceResult("SaveIcon", SaveIcon(mountPoint, icon));
}

int APS5_VABI SaveDataLoadIcon_nid_postfix(const SaveDataMountPoint* mountPoint, SaveDataIcon* icon) {
    std::lock_guard lock(g_mutex);
    return TraceResult("LoadIcon", LoadIcon(mountPoint, icon));
}

int APS5_VABI SaveDataGetMountInfo_nid_postfix(const SaveDataMountPoint* mountPoint, SaveDataMountInfo* info) {
    std::lock_guard lock(g_mutex);
    return TraceResult("GetMountInfo", GetMountInfo(mountPoint, info));
}

// Transactions: a resource groups the writes a later Commit makes durable. Writes here are durable as soon as
// the title's file calls return, so Prepare/Commit only validate the resource and mount point.
int APS5_VABI SaveDataCreateTransactionResource_nid_postfix(std::uint32_t size) {
    (void)size;  // memory the system would reserve for the journal
    std::lock_guard lock(g_mutex);
    if (const int rc = RequireInitialized(); rc != SAVE_DATA_OK) return TraceResult("CreateTransactionResource", rc);
    const std::int32_t id = g_nextTransaction++;
    if (g_nextTransaction <= 0) g_nextTransaction = 1;
    g_transactions.insert(id);
    return TraceResult("CreateTransactionResource", id);
}

int APS5_VABI SaveDataDeleteTransactionResource_nid_postfix(std::int32_t resource) {
    std::lock_guard lock(g_mutex);
    return TraceResult("DeleteTransactionResource", g_transactions.erase(resource) != 0 ? SAVE_DATA_OK : SAVE_DATA_ERROR_PARAMETER);
}

int APS5_VABI SaveDataPrepare_nid_postfix(const SaveDataMountPoint* mountPoint, const SaveDataPrepareParam* param) {
    std::lock_guard lock(g_mutex);
    if (mountPoint == nullptr || param == nullptr) return TraceResult("Prepare", SAVE_DATA_ERROR_PARAMETER);
    if (FindSlot(mountPoint->data) < 0) return TraceResult("Prepare", SAVE_DATA_ERROR_NOT_MOUNTED);
    if (param->resource != 0 && !g_transactions.contains(param->resource)) return TraceResult("Prepare", SAVE_DATA_ERROR_PARAMETER);
    return TraceResult("Prepare", SAVE_DATA_OK);
}

int APS5_VABI SaveDataCommit_nid_postfix(const SaveDataCommitParam* param) {
    std::lock_guard lock(g_mutex);
    if (param == nullptr) return TraceResult("Commit", SAVE_DATA_ERROR_PARAMETER);
    if (param->resource != 0 && !g_transactions.contains(param->resource)) return TraceResult("Commit", SAVE_DATA_ERROR_PARAMETER);
    return TraceResult("Commit", SAVE_DATA_OK);
}

int APS5_VABI SaveDataBackup_nid_postfix(const SaveDataBackup* backup) {
    std::lock_guard lock(g_mutex);
    if (backup == nullptr) return TraceResult("Backup", SAVE_DATA_ERROR_PARAMETER);
    std::string dirName;
    if (!DirNameOf(backup->dir_name, &dirName)) return TraceResult("Backup", SAVE_DATA_ERROR_PARAMETER);
    // The system copies the save to its backup area asynchronously; only the completion event is visible.
    SaveDataEvent event{};
    event.type = EVENT_TYPE_BACKUP;
    event.error_code = SAVE_DATA_OK;
    event.user_id = backup->user_id;
    if (backup->title_id != nullptr) event.title_id = *backup->title_id;
    event.dir_name = *backup->dir_name;
    g_events.push_back(event);
    return TraceResult("Backup", SAVE_DATA_OK);
}

int APS5_VABI SaveDataGetEventResult_nid_postfix(const void* eventParam, SaveDataEvent* event) {
    (void)eventParam;
    std::lock_guard lock(g_mutex);
    if (event == nullptr) return TraceResult("GetEventResult", SAVE_DATA_ERROR_PARAMETER);
    if (g_events.empty()) return TraceResult("GetEventResult", SAVE_DATA_ERROR_NOT_FOUND);
    *event = g_events.front();
    g_events.pop_front();
    return TraceResult("GetEventResult", SAVE_DATA_OK);
}

int APS5_VABI SaveDataSetupSaveDataMemory2_nid_postfix(const SaveDataMemorySetup2* setup, SaveDataMemorySetupResult* result) {
    std::lock_guard lock(g_mutex);
    return TraceResult("SetupMemory2", SetupMemory2(setup, result));
}

int APS5_VABI SaveDataGetSaveDataMemory2_nid_postfix(SaveDataMemoryGet2* get) {
    std::lock_guard lock(g_mutex);
    return TraceResult("GetMemory2", GetMemory2(get));
}

int APS5_VABI SaveDataSetSaveDataMemory2_nid_postfix(const SaveDataMemorySet2* set) {
    std::lock_guard lock(g_mutex);
    return TraceResult("SetMemory2", SetMemory2(set));
}

int APS5_VABI SaveDataSyncSaveDataMemory_nid_postfix(const void* syncParam) {
    std::lock_guard lock(g_mutex);
    if (syncParam == nullptr) return TraceResult("SyncMemory", SAVE_DATA_ERROR_PARAMETER);
    if (const int rc = RequireInitialized(); rc != SAVE_DATA_OK) return TraceResult("SyncMemory", rc);
    // SceSaveDataMemorySync: user id, slot id. Every Set already wrote through to disk.
    std::int32_t userId = 0;
    std::uint32_t slotId = 0;
    std::memcpy(&userId, syncParam, sizeof(userId));
    std::memcpy(&slotId, static_cast<const char*>(syncParam) + 4, sizeof(slotId));
    std::size_t size = 0;
    return TraceResult("SyncMemory", RegularFileSize(MemoryPath(userId, slotId, "bin"), &size) ? SAVE_DATA_OK : SAVE_DATA_ERROR_MEMORY_NOT_READY);
}

// PS4 transfer data does not exist on this machine.
int APS5_VABI SaveDataTransferringMount_nid_postfix(const SaveDataTransferringMount* mount, SaveDataMountResult* result) {
    if (mount == nullptr || result == nullptr) return TraceResult("TransferringMount", SAVE_DATA_ERROR_PARAMETER);
    std::memset(result, 0, sizeof(*result));
    return TraceResult("TransferringMount", SAVE_DATA_ERROR_NOT_FOUND);
}

int APS5_VABI SaveDataTransferringMountPs4_nid_postfix(const SaveDataTransferringMount* mount, SaveDataMountResult* result) {
    return TraceResult("TransferringMountPs4", SaveDataTransferringMount_nid_postfix(mount, result));
}

int APS5_VABI SaveDataDirNameSearchPs4_nid_postfix(const SaveDataDirNameSearchCond* cond, SaveDataDirNameSearchResult* result) {
    if (cond == nullptr || result == nullptr) return TraceResult("DirNameSearchPs4", SAVE_DATA_ERROR_PARAMETER);
    result->hit_num = 0;
    result->set_num = 0;
    return TraceResult("DirNameSearchPs4", SAVE_DATA_OK);
}

int APS5_VABI SaveDataConvert_nid_postfix(const SaveDataConvert* param) {
    std::lock_guard lock(g_mutex);
    return TraceResult("Convert", ConvertSave(param));
}

int APS5_VABI SaveDataGetConvertProgress_nid_postfix(float* progress) {
    std::lock_guard lock(g_mutex);
    if (progress == nullptr) return TraceResult("GetConvertProgress", SAVE_DATA_ERROR_PARAMETER);
    if (const int rc = RequireInitialized(); rc != SAVE_DATA_OK) return TraceResult("GetConvertProgress", rc);
    *progress = g_convertProgress;
    return TraceResult("GetConvertProgress", SAVE_DATA_OK);
}

}  // extern "C"

APS5_EXPORT("TywrFKCoLGY", SaveDataInitialize3_nid_postfix);
APS5_EXPORT("yKDy8S5yLA0", SaveDataTerminate_nid_postfix);
APS5_EXPORT("ZP4e7rlzOUk", SaveDataMount3_nid_postfix);
APS5_EXPORT("uW4vfTwMQVo", SaveDataUmount2_nid_postfix);
APS5_EXPORT("S1GkePI17zQ", SaveDataDelete_nid_postfix);
APS5_EXPORT("dyIhnXq-0SM", SaveDataDirNameSearch_nid_postfix);
APS5_EXPORT("PHnuI4LhuRk", SaveDataDirNameSearch2_nid_postfix);
APS5_EXPORT("85zul--eGXs", SaveDataSetParam_nid_postfix);
APS5_EXPORT("XgvSuIdnMlw", SaveDataGetParam_nid_postfix);
APS5_EXPORT("c88Yy54Mx0w", SaveDataSaveIcon_nid_postfix);
APS5_EXPORT("cGjO3wM3V28", SaveDataLoadIcon_nid_postfix);
APS5_EXPORT("65VH0Qaaz6s", SaveDataGetMountInfo_nid_postfix);
APS5_EXPORT("gjRZNnw0JPE", SaveDataCreateTransactionResource_nid_postfix);
APS5_EXPORT("lJUQuaKqoKY", SaveDataDeleteTransactionResource_nid_postfix);
APS5_EXPORT("sDCBrmc61XU", SaveDataPrepare_nid_postfix);
APS5_EXPORT("ie7qhZ4X0Cc", SaveDataCommit_nid_postfix);
APS5_EXPORT("z1JA8-iJt3k", SaveDataBackup_nid_postfix);
APS5_EXPORT("j8xKtiFj0SY", SaveDataGetEventResult_nid_postfix);
APS5_EXPORT("oQySEUfgXRA", SaveDataSetupSaveDataMemory2_nid_postfix);
APS5_EXPORT("QwOO7vegnV8", SaveDataGetSaveDataMemory2_nid_postfix);
APS5_EXPORT("cduy9v4YmT4", SaveDataSetSaveDataMemory2_nid_postfix);
APS5_EXPORT("wiT9jeC7xPw", SaveDataSyncSaveDataMemory_nid_postfix);
APS5_EXPORT("WAzWTZm1H+I", SaveDataTransferringMount_nid_postfix);
APS5_EXPORT("RjMlsR8EXrw", SaveDataTransferringMountPs4_nid_postfix);
APS5_EXPORT("X4MYzukPc3g", SaveDataDirNameSearchPs4_nid_postfix);
APS5_EXPORT("2mfSRGdshtk", SaveDataConvert_nid_postfix);
APS5_EXPORT("8EA5OMIL1lQ", SaveDataGetConvertProgress_nid_postfix);
