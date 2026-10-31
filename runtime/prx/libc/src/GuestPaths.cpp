// Guest path resolution and mounts — ported from AnyPS5 core/libs/prx/libc/src/General.cpp (GPL-2.0, commit
// 5507642): PathAliases, ResolveHostPath (case-insensitive fallback), Resolve ('..' handling), aliases,
// written-path registry, SetWorkingDirectory, FinalPathComponentIsDot, RelinkedModulePath.
//
// Port changes (native Mac, item PX-FILE):
//  * No host root: AnyPS5 maps guest "/" to the canonical run directory. Here the guest namespace consists of
//    the mounts only (rt/mounts.hpp: /app0 read-only at the user's extracted game directory from the runtime
//    config, /temp0 (+ /temp), /download0, and the save-data aliases libSceSaveData adds). A path outside
//    every mount fails with ENOENT, so guest code can never name an arbitrary host file.
//  * Mounts carry a read-only bit; GuestPathIsReadOnly_nid_no_patch / ResolveWritablePathError_nid_no_patch
//    let writers fail with EROFS on /app0.
//  * The guest working directory is a guest path ("/" at start, as AnyPS5's run-directory root); chdir into
//    a directory outside the mounts is impossible because such paths do not resolve.
//  * Windows branches removed; st_mtim → st_mtimespec on Darwin; CLOCK_REALTIME_COARSE → CLOCK_REALTIME.
//  * chdir/getcwd (libc exports, need the guest heap) and RenameGuestPath belong to the libc port.
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "prx/libc/include/General.hpp"
#include "rt/mounts.hpp"

namespace {
struct Alias {
    std::string prefix;  // guest prefix without leading/trailing slashes
    std::string host;
    bool readOnly = false;
};
struct PathAliases {
    std::mutex mutex;
    std::vector<Alias> entries;
    std::vector<std::string> blocked;
};

PathAliases& Aliases() {
    static PathAliases aliases;
    return aliases;
}

std::string TrimSlashes(const char* path) {
    std::string s(path);
    std::size_t start = 0;
    while (start < s.size() && s[start] == '/') ++start;
    std::size_t end = s.size();
    while (end > start && s[end - 1] == '/') --end;
    return s.substr(start, end - start);
}

bool SameName(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    const auto fold = [](unsigned char value) { return value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value; };
    for (std::size_t i = 0; i < left.size(); ++i)
        if (fold(static_cast<unsigned char>(left[i])) != fold(static_cast<unsigned char>(right[i]))) return false;
    return true;
}

bool HasPrefix(const std::string& path, const std::string& prefix) {
    return path.size() >= prefix.size() && SameName(std::string_view(path).substr(0, prefix.size()), prefix) &&
           (path.size() == prefix.size() || path[prefix.size()] == '/');
}

std::filesystem::path ResolveHostPath(std::filesystem::path root, const std::filesystem::path& relative) {
    const auto direct = root / relative;
    std::error_code error;
    if (std::filesystem::exists(direct, error)) return direct;
    for (const auto& part : relative) {
        const auto candidate = root / part;
        const auto status = std::filesystem::symlink_status(candidate, error);
        if (std::filesystem::exists(status) || (error && error != std::errc::no_such_file_or_directory)) {
            root = candidate;
            continue;
        }
        std::optional<std::filesystem::path> matched;
        const auto name = part.string();
        std::filesystem::directory_iterator entry(root, error), end;
        for (; !error && entry != end; entry.increment(error)) {
            if (!SameName(entry->path().filename().string(), name)) continue;
            if (matched) throw std::runtime_error("Ambiguous case-insensitive guest path: " + candidate.string());
            matched = entry->path();
        }
        root = !error && matched ? *matched : candidate;
    }
    return root;
}

[[noreturn]] void NoSuchGuestPath(const std::string& guestPath, const char* why) {
    throw std::filesystem::filesystem_error(why, guestPath, std::make_error_code(std::errc::no_such_file_or_directory));
}

std::filesystem::path ResolveAlias(const std::string& guestPath) {
    const auto relative = TrimSlashes(guestPath.c_str());
    auto& aliases = Aliases();
    std::lock_guard lock(aliases.mutex);
    for (const auto& prefix : aliases.blocked)
        if (HasPrefix(relative, prefix)) NoSuchGuestPath(guestPath, "Guest mount is unavailable");
    // Longest prefix wins, so a save-data alias nested below another mount is found first.
    const Alias* best = nullptr;
    for (const auto& alias : aliases.entries)
        if (HasPrefix(relative, alias.prefix) && (!best || alias.prefix.size() > best->prefix.size())) best = &alias;
    if (!best) NoSuchGuestPath(guestPath, "Guest path is outside every mount");
    if (relative.size() == best->prefix.size()) return std::filesystem::path(best->host);
    std::filesystem::path result = ResolveHostPath(best->host, relative.substr(best->prefix.size() + 1));
    if (!guestPath.empty() && guestPath.back() == '/') result /= "";
    return result;
}

struct WorkingDirectory {
    std::mutex mutex;
    std::filesystem::path current = "/";  // guest path
};
WorkingDirectory& Directories() {
    static WorkingDirectory state;
    return state;
}

std::filesystem::path HostPath(const std::filesystem::path& guest) { return ResolveAlias(guest.generic_string()); }

void RequireHostDirectory(const std::filesystem::path& guest) {
    const auto host = HostPath(guest);
    std::error_code error;
    const auto status = std::filesystem::status(host, error);
    if (std::filesystem::is_directory(status)) return;
    if (!error) error = std::make_error_code(std::filesystem::exists(status) ? std::errc::not_a_directory : std::errc::no_such_file_or_directory);
    throw std::filesystem::filesystem_error("Guest path component is not a directory", host, error);
}

// Guest-normalized absolute path ('.' and '..' folded; '..' requires its parent to be a directory, as AnyPS5).
std::filesystem::path GuestAbsolute(WorkingDirectory& state, const char* path) {
    std::string text(path);
    for (auto& character : text) if (character == '\\') character = '/';
    const std::filesystem::path input(text);
    const auto relative = (input.is_absolute() ? input : state.current / input).relative_path();
    std::filesystem::path guest("/");
    for (auto part = relative.begin(); part != relative.end(); ++part) {
        if (*part == "..") {
            const auto parent = guest.lexically_normal();
            if (parent.has_relative_path()) RequireHostDirectory(parent);
        }
        guest /= *part;
    }
    auto normal = guest.lexically_normal();
    if (!text.empty() && text.back() == '/' && normal.has_filename()) normal /= "";
    return normal;
}

using WriteMark = timespec;
WriteMark Now() {
    timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return now;
}
bool NotBefore(const WriteMark& time, const WriteMark& mark) {
    if (time.tv_sec == mark.tv_sec) return time.tv_nsec >= mark.tv_nsec;
    return time.tv_sec >= mark.tv_sec;
}
struct WrittenPathRegistry {
    std::mutex syncMutex;
    std::mutex mutex;
    std::map<std::filesystem::path, bool> dirty;
    WriteMark mark = Now();
};
WrittenPathRegistry& Written() {
    static WrittenPathRegistry registry;
    return registry;
}
std::optional<WriteMark> WriteTime(const std::filesystem::path& path) {
    struct stat data;
#if defined(__APPLE__)
    if (::stat(path.c_str(), &data) == 0) return data.st_mtimespec;
#else
    if (::stat(path.c_str(), &data) == 0) return data.st_mtim;
#endif
    if (errno == ENOENT || errno == ENOTDIR) return std::nullopt;
    throw std::system_error(errno, std::generic_category(), "Reading the write time of " + path.string());
}
void FlushPath(const std::filesystem::path& path) {
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (descriptor < 0) {
        if (errno == ENOENT || errno == ENOTDIR || errno == EACCES) return;
        throw std::system_error(errno, std::generic_category(), "Opening " + path.string() + " for sync");
    }
    const int result = ::fsync(descriptor);
    const int error = errno;
    ::close(descriptor);
    if (result != 0 && error != EINVAL) throw std::system_error(error, std::generic_category(), "Flushing " + path.string());
}
bool ChangedSince(const std::filesystem::path& path, const WriteMark& mark) {
    const auto time = WriteTime(path);
    return time && NotBefore(*time, mark);
}
int DirectoryFailure(const std::error_code& error) {
    if (error == std::errc::permission_denied) return 13;
    if (error == std::errc::not_a_directory) return 20;
    if (error == std::errc::no_such_file_or_directory) return 2;
    if (error == std::errc::filename_too_long) return 63;
    if (error == std::errc::too_many_symbolic_link_levels) return 62;
    return 5;
}

// ---- mounts --------------------------------------------------------------------------------------------
struct MountState {
    std::mutex mutex;
    std::optional<rt::mounts::Config> config;
};
MountState& Mounts() {
    static MountState state;
    return state;
}

bool LexicallyWithin(const std::filesystem::path& path, const std::filesystem::path& root) {
    const auto p = path.lexically_normal();
    const auto r = root.lexically_normal();
    auto pi = p.begin();
    for (auto ri = r.begin(); ri != r.end(); ++ri, ++pi) {
        if (ri->empty()) continue;  // trailing separator of root
        if (pi == p.end() || *pi != *ri) return false;
    }
    return true;
}
}  // namespace

namespace rt::mounts {

Config Parse(std::string_view text, const std::filesystem::path& base) {
    Config config;
    std::set<std::string> seen;
    std::istringstream input{std::string(text)};
    std::string line;
    for (int number = 1; std::getline(input, line); ++number) {
        const auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        const auto trim = [](std::string s) {
            const auto b = s.find_first_not_of(" \t\r");
            if (b == std::string::npos) return std::string();
            const auto e = s.find_last_not_of(" \t\r");
            return s.substr(b, e - b + 1);
        };
        line = trim(line);
        if (line.empty()) continue;
        const auto eq = line.find('=');
        const auto where = "runtime config line " + std::to_string(number) + ": ";
        if (eq == std::string::npos) throw std::runtime_error(where + "expected 'key = value'");
        const auto key = trim(line.substr(0, eq));
        const auto value = trim(line.substr(eq + 1));
        if (value.empty()) throw std::runtime_error(where + "empty value for '" + key + "'");
        if (!seen.insert(key).second) throw std::runtime_error(where + "duplicate key '" + key + "'");
        std::filesystem::path p(reinterpret_cast<const char8_t*>(value.c_str()));
        if (p.is_relative()) p = base / p;
        p = p.lexically_normal();
        if (key == "app0") config.app0 = p;
        else if (key == "savedata") config.savedata = p;
        else if (key == "temp") config.temp = p;
        else if (key == "download0") config.download0 = p;
        else throw std::runtime_error(where + "unknown key '" + key + "'");
    }
    for (const char* required : {"app0", "savedata", "temp"})
        if (!seen.count(required)) throw std::runtime_error(std::string("runtime config: missing required key '") + required + "'");
    return config;
}

Config LoadFile(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("runtime config: cannot read " + file.string());
    std::ostringstream text;
    text << in.rdbuf();
    return Parse(text.str(), file.parent_path());
}

void Apply(const Config& config) {
    std::error_code error;
    if (config.app0.empty() || !std::filesystem::is_directory(config.app0, error))
        throw std::runtime_error("runtime config: app0 '" + config.app0.string() + "' is not an existing directory");
    const auto makeDir = [](const char* key, const std::filesystem::path& p) {
        if (p.empty()) throw std::runtime_error(std::string("runtime config: ") + key + " is empty");
        std::error_code e;
        std::filesystem::create_directories(p, e);
        if (e || !std::filesystem::is_directory(p, e))
            throw std::runtime_error(std::string("runtime config: cannot create ") + key + " directory '" + p.string() + "'");
    };
    makeDir("savedata", config.savedata);
    makeDir("temp", config.temp);
    if (!config.download0.empty()) makeDir("download0", config.download0);
    const auto canon = [](const std::filesystem::path& p) { return std::filesystem::weakly_canonical(p).string(); };
    {
        auto& aliases = Aliases();
        std::lock_guard lock(aliases.mutex);
        std::erase_if(aliases.entries, [](const Alias& a) {
            return SameName(a.prefix, "app0") || SameName(a.prefix, "temp0") || SameName(a.prefix, "temp") ||
                   SameName(a.prefix, "download0");
        });
        aliases.entries.push_back({"app0", canon(config.app0), true});
        aliases.entries.push_back({"temp0", canon(config.temp), false});
        aliases.entries.push_back({"temp", canon(config.temp), false});
        if (!config.download0.empty()) aliases.entries.push_back({"download0", canon(config.download0), false});
    }
    auto& mounts = Mounts();
    std::lock_guard lock(mounts.mutex);
    mounts.config = config;
}

const Config& Current() {
    auto& mounts = Mounts();
    std::lock_guard lock(mounts.mutex);
    if (!mounts.config) throw std::runtime_error("guest mounts used before the runtime config was applied");
    return *mounts.config;
}

bool Configured() {
    auto& mounts = Mounts();
    std::lock_guard lock(mounts.mutex);
    return mounts.config.has_value();
}

}  // namespace rt::mounts

extern "C" void AddPathAlias_nid_no_patch(const char* guestPrefix, const char* hostPath) {
    if (guestPrefix == nullptr || hostPath == nullptr) { APS5_INVALID_ARG_EX; }
    auto& aliases = Aliases();
    std::lock_guard lock(aliases.mutex);
    const auto prefix = TrimSlashes(guestPrefix);
    if (prefix.empty()) { APS5_INVALID_ARG_EX; }
    std::erase_if(aliases.blocked, [&](const auto& entry) { return SameName(entry, prefix); });
    for (auto& entry : aliases.entries) {
        if (SameName(entry.prefix, prefix)) {
            if (entry.readOnly) throw std::runtime_error("AddPathAlias: cannot replace the read-only mount /" + prefix);
            entry.host = hostPath;
            return;
        }
    }
    aliases.entries.push_back({prefix, hostPath, false});
}

extern "C" void RemovePathAlias_nid_no_patch(const char* guestPrefix) {
    if (guestPrefix == nullptr) { APS5_INVALID_ARG_EX; }
    auto& aliases = Aliases();
    std::lock_guard lock(aliases.mutex);
    const auto prefix = TrimSlashes(guestPrefix);
    std::erase_if(aliases.entries, [&](const auto& entry) { return !entry.readOnly && SameName(entry.prefix, prefix); });
}

extern "C" void BlockPathAlias_nid_no_patch(const char* guestPrefix) {
    if (guestPrefix == nullptr) { APS5_INVALID_ARG_EX; }
    const auto prefix = TrimSlashes(guestPrefix);
    if (prefix.empty()) { APS5_INVALID_ARG_EX; }
    auto& aliases = Aliases();
    std::lock_guard lock(aliases.mutex);
    std::erase_if(aliases.entries, [&](const auto& entry) { return !entry.readOnly && SameName(entry.prefix, prefix); });
    std::erase_if(aliases.blocked, [&](const auto& entry) { return SameName(entry, prefix); });
    aliases.blocked.push_back(prefix);
}

extern "C" bool GuestPathIsReadOnly_nid_no_patch(const std::filesystem::path& host) {
    auto& aliases = Aliases();
    std::lock_guard lock(aliases.mutex);
    for (const auto& alias : aliases.entries)
        if (alias.readOnly && LexicallyWithin(host, alias.host)) return true;
    return false;
}

extern "C" bool GuestPathIsMountRoot_nid_no_patch(const std::filesystem::path& host) {
    auto normal = host.lexically_normal();
    if (!normal.has_filename() && normal.has_relative_path()) normal = normal.parent_path();
    auto& aliases = Aliases();
    std::lock_guard lock(aliases.mutex);
    for (const auto& alias : aliases.entries) {
        auto root = std::filesystem::path(alias.host).lexically_normal();
        if (!root.has_filename() && root.has_relative_path()) root = root.parent_path();
        if (normal == root) return true;
    }
    return false;
}

extern "C" void RecordWrittenPath_nid_no_patch(const std::filesystem::path& path) {
    auto& registry = Written();
    std::lock_guard lock(registry.mutex);
    registry.dirty[path.lexically_normal()] = true;
}

extern "C" std::vector<std::filesystem::path> WrittenPaths_nid_no_patch() {
    auto& registry = Written();
    std::lock_guard lock(registry.mutex);
    std::vector<std::filesystem::path> paths;
    for (const auto& entry : registry.dirty) paths.push_back(entry.first);
    return paths;
}

extern "C" void SyncWrittenPaths_nid_no_patch() {
    auto& registry = Written();
    std::lock_guard serial(registry.syncMutex);
    const auto start = Now();
    WriteMark mark;
    std::vector<std::pair<std::filesystem::path, bool>> entries;
    {
        std::lock_guard lock(registry.mutex);
        mark = registry.mark;
        registry.mark = start;
        for (auto& [path, dirty] : registry.dirty) {
            entries.emplace_back(path, dirty);
            dirty = false;
        }
    }
    std::set<std::filesystem::path> flushed;
    std::vector<std::filesystem::path> missing;
    for (const auto& [path, dirty] : entries) {
        const auto time = WriteTime(path);
        if (!time) missing.push_back(path);
        if (!dirty && !(time && NotBefore(*time, mark))) continue;
        if (time && flushed.insert(path).second) FlushPath(path);
        for (auto ancestor = path.parent_path(); ancestor.has_relative_path() && !flushed.contains(ancestor) && ChangedSince(ancestor, mark);
             ancestor = ancestor.parent_path()) {
            flushed.insert(ancestor);
            FlushPath(ancestor);
        }
    }
    std::lock_guard lock(registry.mutex);
    for (const auto& path : missing) {
        const auto entry = registry.dirty.find(path);
        if (entry != registry.dirty.end() && !entry->second) registry.dirty.erase(entry);
    }
}

extern "C" std::filesystem::path ResolvePath_nid_no_patch(const char* path) {
    if (!path) { APS5_INVALID_ARG_EX; }
    auto& state = Directories();
    std::lock_guard lock(state.mutex);
    return HostPath(GuestAbsolute(state, path));
}

extern "C" std::filesystem::path RelinkedModulePath_nid_no_patch(const std::filesystem::path& path) {
    // AnyPS5 swaps in "<module>.guest.prx" written by its relinker. Our modules are recompiled dylibs bound by
    // the loader (PX-LOADER), never opened through guest file I/O, so the guest sees the original file.
    return path;
}

extern "C" int SetWorkingDirectory_nid_no_patch(const char* guestPath) {
    if (guestPath == nullptr) return 14;
    auto& state = Directories();
    std::lock_guard lock(state.mutex);
    try {
        const auto guest = GuestAbsolute(state, guestPath);
        const auto host = HostPath(guest);
        std::error_code error;
        if (!std::filesystem::is_directory(host, error)) return error ? DirectoryFailure(error) : 20;
        state.current = guest;
        return 0;
    } catch (const std::bad_alloc&) {
        return 12;
    } catch (const std::filesystem::filesystem_error& error) {
        return DirectoryFailure(error.code());
    }
}

extern "C" std::filesystem::path GuestWorkingDirectory_nid_no_patch() {
    auto& state = Directories();
    std::lock_guard lock(state.mutex);
    return state.current;
}

extern "C" bool FinalPathComponentIsDot_nid_no_patch(const char* path) {
    std::string_view text(path);
    while (!text.empty() && (text.back() == '/' || text.back() == '\\')) text.remove_suffix(1);
    const auto separator = text.find_last_of("/\\");
    const auto component = text.substr(separator == std::string_view::npos ? 0 : separator + 1);
    return component == ".";
}
