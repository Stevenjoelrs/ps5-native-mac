// Ported from AnyPS5 core/libs/prx/libc/src/Rename.cpp (GPL-2.0, commit 5507642).
// Port changes: Windows branch removed; guest errno is set through __error_nid_postfix (separate from host
// errno); both paths resolve as writable, so renames into, out of or inside the read-only /app0 fail EROFS.
#include "prx/libc/include/FilesystemError.hpp"
#include "prx/libc/include/General.hpp"
#include <cerrno>
#include <filesystem>
#include <new>

extern "C" int* APS5_VABI __error_nid_postfix();

std::error_code RenameNative_nid_no_patch(const std::filesystem::path& source, const std::filesystem::path& destination, [[maybe_unused]] bool replacesFile) {
    namespace fs = std::filesystem;
    std::error_code error;
    fs::rename(source, destination, error);
    return error;
}

static int RenamePath_nid_no_patch(const std::filesystem::path& source, const std::filesystem::path& destination) {
    constexpr int GuestEnoent = 2;
    constexpr int GuestEnotdir = 20;
    constexpr int GuestEisdir = 21;
    constexpr int GuestEinval = 22;
    constexpr int GuestEnotempty = 66;
    namespace fs = std::filesystem;
    std::error_code error;
    const auto sourceStatus = fs::symlink_status(source, error);
    if (error && error != std::errc::no_such_file_or_directory) return FilesystemError(error);
    if (sourceStatus.type() == fs::file_type::not_found) return GuestEnoent;

    const auto parent = destination.parent_path().empty() ? fs::path(".") : destination.parent_path();
    error.clear();
    const auto parentStatus = fs::status(parent, error);
    if (error) return FilesystemError(error);
    if (!fs::exists(parentStatus)) return GuestEnoent;
    if (!fs::is_directory(parentStatus)) return GuestEnotdir;

    error.clear();
    const auto destinationStatus = fs::symlink_status(destination, error);
    if (error && error != std::errc::no_such_file_or_directory) return FilesystemError(error);
    const bool destinationExists = destinationStatus.type() != fs::file_type::not_found;
    const bool sourceIsDirectory = fs::is_directory(sourceStatus);
    const bool destinationIsDirectory = destinationExists && fs::is_directory(destinationStatus);
    bool sameFile = false;
    if (destinationExists) {
        error.clear();
        sameFile = fs::equivalent(source, destination, error);
        if (error == std::errc::no_such_file_or_directory) error.clear();
        if (error) return FilesystemError(error);
        if (!sameFile && sourceIsDirectory && !destinationIsDirectory) return GuestEnotdir;
        if (!sameFile && !sourceIsDirectory && destinationIsDirectory) return GuestEisdir;
    }
    if (sourceIsDirectory && !sameFile) {
        error.clear();
        const auto canonicalSource = fs::weakly_canonical(source, error);
        if (error) return FilesystemError(error);
        const auto canonicalDestination = fs::weakly_canonical(destination, error);
        if (error) return FilesystemError(error);
        const auto relative = canonicalDestination.lexically_relative(canonicalSource);
        if (!relative.empty() && *relative.begin() != "..") return GuestEinval;
    }
    if (destinationExists && !sameFile && destinationIsDirectory) {
        error.clear();
        if (!fs::is_empty(destination, error)) {
            return error ? FilesystemError(error) : GuestEnotempty;
        }
    }

    error = RenameNative_nid_no_patch(source, destination, destinationExists && !sourceIsDirectory && !destinationIsDirectory);
    return error ? FilesystemError(error) : 0;
}

extern "C" int RenameGuestPath_nid_no_patch(const char* from, const char* to) {
    int& guestErrno = *__error_nid_postfix();
    if (!from || !to) { guestErrno = 14; return -1; }
    if (!*from || !*to) { guestErrno = 2; return -1; }
    try {
        std::filesystem::path source, destination;
        if (const int error = ResolveWritablePathError_nid_no_patch(from, source)) { guestErrno = error; return -1; }
        if (const int error = ResolveWritablePathError_nid_no_patch(to, destination, GuestWriteIntent::Replace)) { guestErrno = error; return -1; }
        if (GuestPathIsMountRoot_nid_no_patch(source) || GuestPathIsMountRoot_nid_no_patch(destination)) { guestErrno = 16; return -1; }  // EBUSY, review P-1
        const int error = RenamePath_nid_no_patch(source, destination);
        if (error) { guestErrno = error; return -1; }
        RecordWrittenPath_nid_no_patch(source);
        RecordWrittenPath_nid_no_patch(destination);
        return 0;
    } catch (const std::bad_alloc&) { guestErrno = 12; return -1; }
      catch (const std::filesystem::filesystem_error& error) {
        guestErrno = FilesystemError(error.code());
        return -1;
    }
}

extern "C" int APS5_VABI rename_nid_postfix(const char* from, const char* to) {
    return RenameGuestPath_nid_no_patch(from, to);
}
