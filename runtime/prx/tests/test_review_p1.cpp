// Regression tests for review P-1 (reviews/P-1.md): runtime/prx ports of rounds 2-4.
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "guest_fs.hpp"
#include "minitest.hpp"
#include "prx/libkernel/File/include/FileFlags.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "SceTypes.hpp"

extern "C" {
int sceKernelOpen(const char* path, int flags, std::uint16_t mode);
int sceKernelClose(int d);
int sceKernelUnlink(const char* path);
int sceKernelMkdir(const char* path, std::uint16_t mode);
int sceKernelRmdir(const char* path);
int sceKernelRename(const char* from, const char* to);
int mkdir_nid_postfix(const char* path, std::uint16_t mode);
int rename_nid_postfix(const char* from, const char* to);
int* __error_nid_postfix();
int sceKernelAllocateMainDirectMemory(size_t, size_t, int, int64_t*);
int sceKernelGetDirectMemoryType(int64_t, int*, int64_t*, int64_t*);
int sceKernelMapDirectMemory2(void**, size_t, int, int, int, int64_t, size_t);
int sceKernelReleaseDirectMemory(int64_t, size_t);
int sceKernelVirtualQuery(const void*, int, VirtualQueryInfo*, uint64_t);
int sceKernelMapDirectMemory(void**, size_t, int, int, int64_t, size_t);
int sceKernelMtypeprotect(const void*, size_t, int, int);
}

namespace fs = std::filesystem;

// FreeBSD namei order on a read-only file system: lookup errors of the path (ENOENT/ENOTDIR) and of the last
// name (ENOENT for a name that must exist, EEXIST for mkdir/O_EXCL) come before EROFS. The port returned EROFS
// for all of them; sceKernelMkdir of an existing /app0 directory returned EROFS where AnyPS5 and the PS5 give
// EEXIST (a CreateDirectoryTree-style walk treats EEXIST as success).
TEST(review_p1_read_only_mount_errors_follow_lookup_precedence) {
    prxtest::EnsureGuestFs();
    CHECK(sceKernelMkdir("/app0/sce_sys", 0755) == SCE_KERNEL_ERROR_EEXIST);
    CHECK(sceKernelMkdir("/app0", 0755) == SCE_KERNEL_ERROR_EEXIST);
    CHECK(mkdir_nid_postfix("/app0/sce_sys", 0755) == -1 && *__error_nid_postfix() == 17);
    CHECK(sceKernelMkdir("/app0/missing/child", 0755) == SCE_KERNEL_ERROR_ENOENT);
    CHECK(sceKernelMkdir("/app0/sce_sys/param.json/child", 0755) == SCE_KERNEL_ERROR_ENOTDIR);
    CHECK(sceKernelMkdir("/app0/newdir", 0755) == SCE_KERNEL_ERROR_EROFS);
    CHECK(sceKernelUnlink("/app0/no-such-file") == SCE_KERNEL_ERROR_ENOENT);
    CHECK(sceKernelRmdir("/app0/no-such-dir") == SCE_KERNEL_ERROR_ENOENT);
    CHECK(sceKernelRename("/app0/no-such-file", "/temp0/x") == SCE_KERNEL_ERROR_ENOENT);
    CHECK(rename_nid_postfix("/app0/no-such-file", "/temp0/x") == -1 && *__error_nid_postfix() == 2);
    // open: O_CREAT|O_EXCL existing -> EEXIST; O_CREAT existing read-only -> opens; missing parent -> ENOENT;
    // missing name without O_CREAT -> ENOENT; write open of a directory -> EISDIR; real writes -> EROFS.
    CHECK(sceKernelOpen("/app0/sce_sys/param.json", SCE_KERNEL_O_RDWR | SCE_KERNEL_O_CREAT | SCE_KERNEL_O_EXCL, 0644) == SCE_KERNEL_ERROR_EEXIST);
    const int fd = sceKernelOpen("/app0/sce_sys/param.json", SCE_KERNEL_O_RDONLY | SCE_KERNEL_O_CREAT, 0644);
    CHECK(fd >= 0);
    if (fd >= 0) CHECK(sceKernelClose(fd) == 0);
    CHECK(sceKernelOpen("/app0/missing/new.txt", SCE_KERNEL_O_WRONLY | SCE_KERNEL_O_CREAT, 0644) == SCE_KERNEL_ERROR_ENOENT);
    CHECK(sceKernelOpen("/app0/no-such-file", SCE_KERNEL_O_RDWR, 0) == SCE_KERNEL_ERROR_ENOENT);
    CHECK(sceKernelOpen("/app0/sce_sys", SCE_KERNEL_O_RDWR, 0) == SCE_KERNEL_ERROR_EISDIR);
    CHECK(sceKernelOpen("/app0/new.txt", SCE_KERNEL_O_WRONLY | SCE_KERNEL_O_CREAT, 0644) == SCE_KERNEL_ERROR_EROFS);
    CHECK(sceKernelOpen("/app0/sce_sys/param.json", SCE_KERNEL_O_RDWR, 0) == SCE_KERNEL_ERROR_EROFS);
    CHECK(!fs::exists(prxtest::EnsureGuestFs().app0 / "newdir"));
    CHECK(!fs::exists(prxtest::EnsureGuestFs().app0 / "new.txt"));
}

// rmdir/rename of a guest mount point removed or moved the host directory the runtime config names (an empty
// /temp0 could be deleted, /download0 renamed away). FreeBSD refuses both with EBUSY.
TEST(review_p1_mount_points_cannot_be_removed_or_renamed) {
    const auto& g = prxtest::EnsureGuestFs();
    CHECK(sceKernelRmdir("/temp0") == SCE_KERNEL_ERROR_EBUSY);
    CHECK(sceKernelRmdir("/temp0/") == SCE_KERNEL_ERROR_EBUSY);
    CHECK(sceKernelRmdir("/temp") == SCE_KERNEL_ERROR_EBUSY);
    CHECK(sceKernelRename("/temp0", "/temp0/moved") == SCE_KERNEL_ERROR_EBUSY);
    CHECK(rename_nid_postfix("/temp0", "/temp0/moved") == -1 && *__error_nid_postfix() == 16);
    REQUIRE(sceKernelMkdir("/temp0/p1dir", 0755) == 0);
    CHECK(sceKernelRename("/temp0/p1dir", "/temp0") == SCE_KERNEL_ERROR_EBUSY);
    CHECK(fs::is_directory(g.temp));
    CHECK(sceKernelRmdir("/temp0/p1dir") == 0);  // ordinary directories still work
}

// sceKernelMapDirectMemory2 (imported by the game) ignored its memory-type argument: the view and its physical
// pages kept the allocation's type. The PS5 maps and sets the type (-1 keeps it).
TEST(review_p1_map_direct_memory2_sets_the_memory_type) {
    prxtest::EnsureGuestFs();
    constexpr std::size_t page = 0x4000;
    constexpr int wb = 0, wc = 3, rw = 3;
    int64_t phys = -1;
    REQUIRE(sceKernelAllocateMainDirectMemory(2 * page, 0, wb, &phys) == 0);
    void* a = nullptr;
    REQUIRE(sceKernelMapDirectMemory2(&a, 2 * page, wc, rw, 0, phys, 0) == 0);
    VirtualQueryInfo info{};
    REQUIRE(sceKernelVirtualQuery(a, 0, &info, sizeof(info)) == 0);
    CHECK(info.is_direct && info.memory_type == wc);
    int type = -1;
    int64_t start = 0, end = 0;
    CHECK(sceKernelGetDirectMemoryType(phys, &type, &start, &end) == 0 && type == wc);
    CHECK(sceKernelReleaseDirectMemory(phys, 2 * page) == 0);
}

// A new view of physical pages whose type was changed (sceKernelMtypeprotect / sceKernelMapDirectMemory2) took
// the allocation-time type from the backing object, so two views of the same pages disagreed and
// MapDirectMemory2(type -1, "keep") reported the stale type.
TEST(review_p1_new_views_take_the_current_physical_memory_type) {
    prxtest::EnsureGuestFs();
    constexpr std::size_t page = 0x4000;
    constexpr int wb = 0, wc = 3, uc = 6, rw = 3;
    int64_t phys = -1;
    REQUIRE(sceKernelAllocateMainDirectMemory(2 * page, 0, wb, &phys) == 0);
    void* a = nullptr;
    REQUIRE(sceKernelMapDirectMemory(&a, 2 * page, rw, 0, phys, 0) == 0);
    REQUIRE(sceKernelMtypeprotect(a, page, wc, rw) == 0);  // first page only
    void* b = nullptr;
    REQUIRE(sceKernelMapDirectMemory(&b, 2 * page, rw, 0, phys, 0) == 0);
    VirtualQueryInfo info{};
    REQUIRE(sceKernelVirtualQuery(b, 0, &info, sizeof(info)) == 0);
    CHECK(info.memory_type == wc && info.end - info.start == page);
    REQUIRE(sceKernelVirtualQuery(static_cast<char*>(b) + page, 0, &info, sizeof(info)) == 0);
    CHECK(info.memory_type == wb);
    void* c = nullptr;
    REQUIRE(sceKernelMapDirectMemory2(&c, page, uc, rw, 0, phys + int64_t(page), 0) == 0);
    void* d = nullptr;
    REQUIRE(sceKernelMapDirectMemory2(&d, page, -1, rw, 0, phys + int64_t(page), 0) == 0);  // -1: keep
    REQUIRE(sceKernelVirtualQuery(d, 0, &info, sizeof(info)) == 0);
    CHECK(info.memory_type == uc);
    CHECK(sceKernelReleaseDirectMemory(phys, 2 * page) == 0);
}
