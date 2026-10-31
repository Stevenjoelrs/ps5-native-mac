// libkernel file I/O over the guest mounts (prx/libkernel/File, prx/libc/src/GuestPaths.cpp, Rename.cpp).
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include "guest_fs.hpp"
#include "minitest.hpp"
#include "prx/libkernel/File/include/FileFlags.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "SceTypes.hpp"

extern "C" {
int sceKernelOpen(const char* path, int flags, std::uint16_t mode);
int sceKernelClose(int d);
std::int64_t sceKernelRead(int d, void* buf, std::size_t nbytes);
std::int64_t sceKernelWrite(int d, const void* buf, std::size_t nbytes);
std::int64_t sceKernelLseek(int d, std::int64_t offset, int whence);
int sceKernelStat(const char* path, FileStat* sb);
int sceKernelFstat(int d, FileStat* sb);
int sceKernelUnlink(const char* path);
int sceKernelGetdents(int fd, char* buf, int nbytes);
int sceKernelMkdir(const char* path, std::uint16_t mode);
int sceKernelRmdir(const char* path);
int sceKernelRename(const char* from, const char* to);
std::int64_t sceKernelPread(int d, void* buf, std::size_t nbytes, std::int64_t offset);
std::int64_t sceKernelPwrite(int d, const void* buf, std::size_t nbytes, std::int64_t offset);
int rename_nid_postfix(const char* from, const char* to);
int* __error_nid_postfix();
}

namespace fs = std::filesystem;

TEST(file_read_from_app0) {
    prxtest::EnsureGuestFs();
    const int fd = sceKernelOpen("/app0/Data/Paks/pak0.bin", SCE_KERNEL_O_RDONLY, 0);
    REQUIRE(fd >= 0);
    char buf[16] = {};
    CHECK(sceKernelRead(fd, buf, 4) == 4);
    CHECK(std::memcmp(buf, "0123", 4) == 0);
    CHECK(sceKernelLseek(fd, 2, 1 /*SEEK_CUR*/) == 6);
    CHECK(sceKernelRead(fd, buf, sizeof buf) == 4);
    CHECK(std::memcmp(buf, "6789", 4) == 0);
    CHECK(sceKernelPread(fd, buf, 3, 1) == 3 && std::memcmp(buf, "123", 3) == 0);
    FileStat st{};
    CHECK(sceKernelFstat(fd, &st) == 0);
    CHECK(st.st_size == 10);
    CHECK(sceKernelClose(fd) == 0);
    CHECK(sceKernelClose(fd) == SCE_KERNEL_ERROR_EBADF);
    CHECK(sceKernelStat("/app0/sce_sys/param.json", &st) == 0);
    CHECK((st.st_mode & 0170000) == 0100000);
    CHECK(sceKernelStat("/app0/sce_sys", &st) == 0 && (st.st_mode & 0170000) == 0040000);
}

TEST(file_app0_is_read_only) {
    const auto& g = prxtest::EnsureGuestFs();
    CHECK(sceKernelOpen("/app0/new.txt", SCE_KERNEL_O_WRONLY | SCE_KERNEL_O_CREAT, 0644) == SCE_KERNEL_ERROR_EROFS);
    CHECK(sceKernelOpen("/app0/sce_sys/param.json", SCE_KERNEL_O_RDWR, 0) == SCE_KERNEL_ERROR_EROFS);
    CHECK(sceKernelOpen("/app0/sce_sys/param.json", SCE_KERNEL_O_RDONLY | SCE_KERNEL_O_TRUNC, 0) == SCE_KERNEL_ERROR_EROFS);
    CHECK(sceKernelUnlink("/app0/sce_sys/param.json") == SCE_KERNEL_ERROR_EROFS);
    CHECK(sceKernelMkdir("/app0/newdir", 0755) == SCE_KERNEL_ERROR_EROFS);
    CHECK(sceKernelRmdir("/app0/Data/Paks") == SCE_KERNEL_ERROR_EROFS);
    CHECK(sceKernelRename("/app0/sce_sys/param.json", "/temp0/stolen.json") == SCE_KERNEL_ERROR_EROFS);
    CHECK(rename_nid_postfix("/app0/sce_sys/param.json", "/temp0/stolen.json") == -1 && *__error_nid_postfix() == 30);
    CHECK(!fs::exists(g.app0 / "new.txt") && !fs::exists(g.app0 / "newdir"));
    CHECK(fs::exists(g.app0 / "sce_sys" / "param.json") && fs::exists(g.app0 / "Data" / "Paks"));
}

TEST(file_paths_outside_mounts_do_not_exist) {
    prxtest::EnsureGuestFs();
    FileStat st{};
    CHECK(sceKernelStat("/etc/passwd", &st) == SCE_KERNEL_ERROR_ENOENT);
    CHECK(sceKernelOpen("/etc/passwd", SCE_KERNEL_O_RDONLY, 0) == SCE_KERNEL_ERROR_ENOENT);
    CHECK(sceKernelOpen("/app0/../etc/passwd", SCE_KERNEL_O_RDONLY, 0) == SCE_KERNEL_ERROR_ENOENT);
    CHECK(sceKernelOpen("/temp0/../../tmp/x", SCE_KERNEL_O_WRONLY | SCE_KERNEL_O_CREAT, 0644) == SCE_KERNEL_ERROR_ENOENT);
}

TEST(file_write_rename_and_directories_in_temp0) {
    const auto& g = prxtest::EnsureGuestFs();
    REQUIRE(sceKernelMkdir("/temp0/cache", 0755) == 0);
    const int fd = sceKernelOpen("/temp0/cache/a.bin", SCE_KERNEL_O_RDWR | SCE_KERNEL_O_CREAT | SCE_KERNEL_O_TRUNC, 0644);
    REQUIRE(fd >= 0);
    CHECK(sceKernelWrite(fd, "hello world", 11) == 11);
    CHECK(sceKernelPwrite(fd, "W", 1, 6) == 1);
    char buf[16] = {};
    CHECK(sceKernelPread(fd, buf, 11, 0) == 11);
    CHECK(std::string(buf, 11) == "hello World");
    CHECK(sceKernelClose(fd) == 0);
    CHECK(sceKernelRename("/temp0/cache/a.bin", "/temp0/cache/b.bin") == 0);
    CHECK(fs::exists(g.temp / "cache" / "b.bin") && !fs::exists(g.temp / "cache" / "a.bin"));
    CHECK(sceKernelRename("/temp0/cache/b.bin", "/app0/b.bin") == SCE_KERNEL_ERROR_EROFS);
    CHECK(sceKernelRmdir("/temp0/cache") != 0);  // not empty
    CHECK(sceKernelUnlink("/temp0/cache/b.bin") == 0);
    CHECK(sceKernelRmdir("/temp0/cache") == 0);
    CHECK(!fs::exists(g.temp / "cache"));
}

static std::set<std::string> ReadDirectory(int fd, int chunk) {
    std::set<std::string> names;
    std::string buffer(static_cast<std::size_t>(chunk), '\0');
    for (int guard = 0; guard < 64; ++guard) {
        const int n = sceKernelGetdents(fd, buffer.data(), chunk);
        if (n <= 0) break;
        for (int off = 0; off < n;) {
            std::uint16_t reclen = 0;
            std::memcpy(&reclen, buffer.data() + off + 4, 2);
            const auto namelen = static_cast<unsigned char>(buffer[static_cast<std::size_t>(off) + 7]);
            names.insert(std::string(buffer.data() + off + 8, namelen));
            if (reclen == 0) return names;
            off += reclen;
        }
    }
    return names;
}

TEST(file_getdents_lists_a_directory_in_chunks) {
    const auto& g = prxtest::EnsureGuestFs();
    for (int i = 0; i < 5; ++i) std::ofstream(g.app0 / "Data" / ("file" + std::to_string(i) + ".txt")) << i;
    const int fd = sceKernelOpen("/app0/Data", SCE_KERNEL_O_RDONLY | SCE_KERNEL_O_DIRECTORY, 0);
    REQUIRE(fd >= 0);
    const auto all = ReadDirectory(fd, 4096);
    CHECK(all.count(".") && all.count("..") && all.count("Paks") && all.count("file4.txt"));
    CHECK(all.size() == 8);
    // Small buffers: the descriptor offset is the cookie, so a second pass after rewinding sees the same set.
    CHECK(sceKernelLseek(fd, 0, 0) == 0);
    CHECK(ReadDirectory(fd, 32) == all);
    char tiny[8];
    CHECK(sceKernelLseek(fd, 0, 0) == 0);
    CHECK(sceKernelGetdents(fd, tiny, sizeof tiny) < 0);  // no record fits: EINVAL
    CHECK(sceKernelClose(fd) == 0);
}
