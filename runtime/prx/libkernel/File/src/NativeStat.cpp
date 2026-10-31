#include "prx/libkernel/File/include/NativeStat.hpp"

// Port: Darwin names the stat timestamps st_*timespec.
#if defined(__APPLE__)
#define HOST_ST_ATIM(s) (s).st_atimespec
#define HOST_ST_MTIM(s) (s).st_mtimespec
#define HOST_ST_CTIM(s) (s).st_ctimespec
#else
#define HOST_ST_ATIM(s) (s).st_atim
#define HOST_ST_MTIM(s) (s).st_mtim
#define HOST_ST_CTIM(s) (s).st_ctim
#endif
#include "prx/libkernel/File/include/DirectoryDescriptor.hpp"
#include "prx/libc/include/General.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>

#include <sys/stat.h>
using NativeStat = struct stat;
static int DoStat(const std::filesystem::path& p, NativeStat* st) {
    return ::stat(p.c_str(), st);
}
static int DoFstat(int fd, NativeStat* st) {
    return ::fstat(fd, st);
}
static int DoLstat(const std::filesystem::path& p, NativeStat* st) {
    return ::lstat(p.c_str(), st);
}

static void CopyNativeStat(const NativeStat& st, FileStat* sb) {
    *sb = FileStat{};
    sb->st_mode = static_cast<std::uint16_t>(st.st_mode);
    sb->st_size = static_cast<std::int64_t>(st.st_size);
    sb->st_dev = static_cast<std::uint32_t>(st.st_dev);
    sb->st_ino = static_cast<std::uint32_t>(st.st_ino);
    sb->st_nlink = static_cast<std::uint16_t>(st.st_nlink);
    sb->st_uid = st.st_uid;
    sb->st_gid = st.st_gid;
    sb->st_rdev = static_cast<std::uint32_t>(st.st_rdev);
    sb->st_blksize = static_cast<std::uint32_t>(st.st_blksize);
    sb->st_blocks = static_cast<std::int64_t>(st.st_blocks);
    sb->st_atim.tv_sec = static_cast<std::int64_t>(HOST_ST_ATIM(st).tv_sec);
    sb->st_atim.tv_nsec = static_cast<std::int64_t>(HOST_ST_ATIM(st).tv_nsec);
    sb->st_mtim.tv_sec = static_cast<std::int64_t>(HOST_ST_MTIM(st).tv_sec);
    sb->st_mtim.tv_nsec = static_cast<std::int64_t>(HOST_ST_MTIM(st).tv_nsec);
    sb->st_ctim.tv_sec = static_cast<std::int64_t>(HOST_ST_CTIM(st).tv_sec);
    sb->st_ctim.tv_nsec = static_cast<std::int64_t>(HOST_ST_CTIM(st).tv_nsec);
#if defined(__APPLE__)
    sb->st_birthtim.tv_sec = static_cast<std::int64_t>(st.st_birthtimespec.tv_sec);
    sb->st_birthtim.tv_nsec = static_cast<std::int64_t>(st.st_birthtimespec.tv_nsec);
#elif defined(__linux__)
    sb->st_birthtim = sb->st_ctim;
#else
    sb->st_birthtim.tv_sec = static_cast<std::int64_t>(st.st_birthtim.tv_sec);
    sb->st_birthtim.tv_nsec = static_cast<std::int64_t>(st.st_birthtim.tv_nsec);
#endif
}

namespace File {

std::filesystem::path PathOrRelinkedModule(const std::filesystem::path& nativePath) {
    std::error_code error;
    if (std::filesystem::exists(std::filesystem::symlink_status(nativePath, error))) return nativePath;
    return RelinkedModulePath_nid_no_patch(nativePath);
}

void FillFileStat(const std::filesystem::path& nativePath, FileStat* sb) {
    NativeStat st{};
    if (DoStat(nativePath, &st) != 0) {
        throw std::runtime_error(std::string("FillFileStat: stat failed for ") + nativePath.string());
    }
    CopyNativeStat(st, sb);
}

void FillFileStat(int nativeDescriptor, FileStat* sb) {
    NativeStat st{};
    if (DoFstat(nativeDescriptor, &st) != 0) {
        throw std::runtime_error(std::string("FillFileStat: fstat failed for fd ") + std::to_string(nativeDescriptor));
    }
    CopyNativeStat(st, sb);
}

bool FillFileStatFromDescriptor(int fd, FileStat* sb) {
    NativeStat st{};
    if (DoFstat(fd, &st) != 0) return false;
    CopyNativeStat(st, sb);
    return true;
}

bool FillLinkStat(const std::filesystem::path& nativePath, FileStat* sb) {
    NativeStat st{};
    if (DoLstat(nativePath, &st) != 0) return false;
    CopyNativeStat(st, sb);
    return true;
}

}
