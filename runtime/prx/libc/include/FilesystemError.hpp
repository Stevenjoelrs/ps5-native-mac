// Ported from AnyPS5 core/libs/prx/libc/include/FilesystemError.hpp (GPL-2.0, commit 5507642).
// Port addition: ResolveWritablePathError_nid_no_patch (EROFS for paths in a read-only mount, /app0).
#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_FILESYSTEMERROR_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_FILESYSTEMERROR_HPP

#include <system_error>
#include "General.hpp"

inline int FilesystemError(const std::error_code& error) {
    if (error == std::errc::no_such_file_or_directory) return 2;
    if (error == std::errc::permission_denied) return 13;
    if (error == std::errc::operation_not_permitted) return 1;
    if (error == std::errc::not_a_directory) return 20;
    if (error == std::errc::is_a_directory) return 21;
    if (error == std::errc::directory_not_empty) return 66;
    if (error == std::errc::device_or_resource_busy) return 16;
    if (error == std::errc::read_only_file_system) return 30;
    if (error == std::errc::filename_too_long) return 63;
    if (error == std::errc::too_many_symbolic_link_levels) return 62;
    if (error == std::errc::not_enough_memory) return 12;
    if (error == std::errc::invalid_argument) return 22;
    if (error == std::errc::cross_device_link) return 18;
    if (error == std::errc::file_exists) return 17;
    if (error == std::errc::no_space_on_device) return 28;
    return 5;
}

std::error_code RenameNative_nid_no_patch(const std::filesystem::path& source, const std::filesystem::path& destination, bool replacesFile);

inline int ResolvePathError_nid_no_patch(const char* path, std::filesystem::path& resolved) {
    try {
        resolved = ResolvePath_nid_no_patch(path);
        return 0;
    } catch (const std::filesystem::filesystem_error& error) {
        if (error.code() == std::errc::illegal_byte_sequence) return 2;
        return FilesystemError(error.code());
    }
}

// What a write-type operation does to its last path component, which decides the error a read-only mount
// reports. FreeBSD namei() looks up every intermediate component first (ENOENT/ENOTDIR), then the last one:
// DELETE/RENAME-source lookups of a missing name fail ENOENT, mkdir/O_EXCL of an existing name EEXIST, and
// only then does the read-only check give EROFS (vfs_lookup.c lookup(), kern_mkdirat, vn_open_cred).
enum class GuestWriteIntent {
    Modify,           // the name must exist: unlink, rmdir, rename source, chmod, truncate, utimes, open without O_CREAT
    CreateExclusive,  // the name must not exist: mkdir, open O_CREAT|O_EXCL
    Replace,          // created or replaced: rename destination, open O_CREAT
};

// Error for a write-type operation on `resolved`, a host path inside a read-only mount (review P-1).
inline int ReadOnlyMountError_nid_no_patch(const std::filesystem::path& resolved, GuestWriteIntent intent) {
    namespace fs = std::filesystem;
    std::error_code error;
    const auto target = resolved.has_filename() ? resolved : resolved.parent_path();
    auto ancestor = target.parent_path();
    while (!fs::exists(fs::status(ancestor, error)) && ancestor.has_relative_path()) ancestor = ancestor.parent_path();
    if (ancestor != target.parent_path()) return fs::is_directory(fs::status(ancestor, error)) ? 2 : 20;
    if (!fs::is_directory(fs::status(ancestor, error))) return 20;
    const bool exists = fs::exists(fs::symlink_status(target, error));
    if (intent == GuestWriteIntent::Modify && !exists) return 2;
    if (intent == GuestWriteIntent::CreateExclusive && exists) return 17;
    return 30;
}

// Resolve a guest path that is about to be created, written, truncated, renamed or removed: as
// ResolvePathError, but a path inside a read-only mount fails as FreeBSD does on a read-only file system
// (ENOENT/ENOTDIR/EEXIST by lookup precedence, otherwise EROFS 30).
inline int ResolveWritablePathError_nid_no_patch(const char* path, std::filesystem::path& resolved,
                                                 GuestWriteIntent intent = GuestWriteIntent::Modify) {
    if (const int error = ResolvePathError_nid_no_patch(path, resolved)) return error;
    return GuestPathIsReadOnly_nid_no_patch(resolved) ? ReadOnlyMountError_nid_no_patch(resolved, intent) : 0;
}

#endif
