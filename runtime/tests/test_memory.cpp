// Virtual-memory tests: fixed placement, alignment, protection, decommit, aliasing.
#include <cstdint>
#include <cstring>

#include <cstdlib>

#include <sys/stat.h>

#include "minitest.hpp"
#include "platform/memory.hpp"

using namespace rt::platform;

namespace {

std::uint8_t* P(std::uint64_t a) { return reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(a)); }

// A free, aligned range to use for fixed-placement tests: reserve anywhere, release, reuse.
std::uint64_t FreeRange(std::uint64_t size, std::uint64_t align) {
    std::uint64_t a = 0;
    if (!Reserve(&a, size, Placement::Anywhere, align)) return 0;
    Release(a, size);
    return a;
}

}  // namespace

TEST(page_size_is_power_of_two) {
    const std::size_t p = PageSize();
    CHECK(p >= 4096);
    CHECK((p & (p - 1)) == 0);
}

TEST(reserve_anywhere_honours_alignment) {
    const std::uint64_t page = PageSize();
    for (std::uint64_t align : {page, std::uint64_t{64 * 1024}, std::uint64_t{2 * 1024 * 1024}}) {
        if (align < page) continue;
        std::uint64_t a = 0;
        REQUIRE(Reserve(&a, 4 * page, Placement::Anywhere, align).ok());
        CHECK(a != 0);
        CHECK((a & (align - 1)) == 0);
        RegionInfo info;
        REQUIRE(Query(a, &info).ok());
        CHECK(info.mapped);
        CHECK(info.prot == ProtNone);
        CHECK(Release(a, 4 * page).ok());
    }
}

TEST(reserve_rejects_bad_arguments) {
    const std::uint64_t page = PageSize();
    std::uint64_t a = 0;
    CHECK(Reserve(&a, 0, Placement::Anywhere).err == Err::Invalid);
    CHECK(Reserve(&a, page + 1, Placement::Anywhere).err == Err::Unaligned);
    CHECK(Reserve(&a, page, Placement::Anywhere, page * 3).err == Err::Unaligned);  // not a power of two
    CHECK(Reserve(&a, page, Placement::Anywhere, page / 2).err == Err::Unaligned);  // below page size
    a = page + 8;
    CHECK(Reserve(&a, page, Placement::FixedNoReplace).err == Err::Unaligned);
    CHECK(Reserve(nullptr, page, Placement::Anywhere).err == Err::Invalid);
    a = ~0ull & ~(page - 1);
    CHECK(Reserve(&a, 2 * page, Placement::FixedNoReplace).err == Err::Invalid);  // wraps
}

TEST(fixed_no_replace_fails_on_occupied_range) {
    const std::uint64_t page = PageSize();
    const std::uint64_t base = FreeRange(8 * page, page);
    REQUIRE(base != 0);
    std::uint64_t a = base;
    REQUIRE(Reserve(&a, 8 * page, Placement::FixedNoReplace).ok());
    CHECK(a == base);
    std::uint64_t b = base + 2 * page;
    CHECK(Reserve(&b, page, Placement::FixedNoReplace).err == Err::NoSpace);
    // Overlapping the tail end also fails.
    std::uint64_t c = base + 7 * page;
    CHECK(Reserve(&c, 2 * page, Placement::FixedNoReplace).err == Err::NoSpace);
    // Replacing inside our own reservation works.
    std::uint64_t d = base + 2 * page;
    CHECK(Reserve(&d, page, Placement::FixedReplace).ok());
    CHECK(Release(base, 8 * page).ok());
}

TEST(commit_gives_zeroed_writable_memory_and_decommit_discards) {
    const std::uint64_t page = PageSize();
    std::uint64_t a = 0;
    REQUIRE(Reserve(&a, 4 * page, Placement::Anywhere).ok());
    REQUIRE(Commit(a + page, 2 * page, ProtReadWrite).ok());
    std::uint8_t* p = P(a + page);
    bool zero = true;
    for (std::uint64_t i = 0; i < 2 * page; ++i) zero = zero && p[i] == 0;
    CHECK(zero);
    std::memset(p, 0xA5, 2 * page);
    CHECK(p[2 * page - 1] == 0xA5);

    RegionInfo info;
    REQUIRE(Query(a + page, &info).ok());
    CHECK(info.mapped && info.prot == ProtReadWrite);
    CHECK(info.base <= a + page && info.base + info.size >= a + 3 * page);

    REQUIRE(Decommit(a + page, 2 * page).ok());
    REQUIRE(Query(a + page, &info).ok());
    CHECK(info.prot == ProtNone);
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { *reinterpret_cast<volatile std::uint8_t*>(p) = 1; })));

    REQUIRE(Commit(a + page, 2 * page, ProtReadWrite).ok());
    CHECK(p[0] == 0 && p[2 * page - 1] == 0);  // contents were discarded
    CHECK(Release(a, 4 * page).ok());
}

TEST(protect_enforces_read_only_and_no_access) {
    const std::uint64_t page = PageSize();
    std::uint64_t a = 0;
    REQUIRE(Reserve(&a, 2 * page, Placement::Anywhere).ok());
    REQUIRE(Commit(a, 2 * page, ProtReadWrite).ok());
    std::uint8_t* p = P(a);
    p[0] = 7;
    REQUIRE(Protect(a, page, ProtRead).ok());
    CHECK(p[0] == 7);
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { *reinterpret_cast<volatile std::uint8_t*>(p) = 1; })));
    // The second page is still writable.
    CHECK(minitest::ChildSignal([&] { *reinterpret_cast<volatile std::uint8_t*>(p + page) = 1; }) == 0);
    REQUIRE(Protect(a, page, ProtNone).ok());
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { (void)*reinterpret_cast<volatile std::uint8_t*>(p); })));
    REQUIRE(Protect(a, page, ProtReadWrite).ok());
    p[0] = 9;
    CHECK(p[0] == 9);
    CHECK(Protect(a, page, static_cast<Prot>(4)).err == Err::Invalid);  // no exec, ever
    CHECK(Protect(a + 1, page, ProtRead).err == Err::Unaligned);
    CHECK(Release(a, 2 * page).ok());
}

TEST(query_reports_unmapped_holes) {
    const std::uint64_t page = PageSize();
    const std::uint64_t base = FreeRange(3 * page, page);
    REQUIRE(base != 0);
    std::uint64_t a = base + 2 * page;
    REQUIRE(Reserve(&a, page, Placement::FixedNoReplace).ok());
    RegionInfo info;
    const Status s = Query(base, &info);
    REQUIRE(s.ok());
    CHECK(!info.mapped);
    CHECK(info.base > base);
    CHECK(info.base <= base + 2 * page);
    CHECK(Release(a, page).ok());
}

TEST(guest_style_layout_at_fixed_addresses) {
    // The shape libkernel will use: one large reservation, then carve committed pieces inside it.
    const std::uint64_t page = PageSize();
    const std::uint64_t arena_size = 1024 * page;
    std::uint64_t arena = 0;
    REQUIRE(Reserve(&arena, arena_size, Placement::Anywhere, 2 * 1024 * 1024).ok());
    for (int i = 0; i < 16; ++i) {
        const std::uint64_t at = arena + static_cast<std::uint64_t>(i) * 64 * page;
        REQUIRE(Commit(at, 4 * page, ProtReadWrite).ok());
        *P(at) = static_cast<std::uint8_t>(i);
    }
    bool ok = true;
    for (int i = 0; i < 16; ++i) ok = ok && *P(arena + static_cast<std::uint64_t>(i) * 64 * page) == i;
    CHECK(ok);
    CHECK(Release(arena, arena_size).ok());
}

#if defined(__linux__)
#include <cstdio>
#include <string>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

TEST(query_is_not_fooled_by_long_maps_lines) {
    // Review R-0: the Linux Query read /proc/self/maps with a 512-byte fgets buffer; the tail of a longer
    // line (a file mapping with a long path) was parsed as if it were a new region line. A path whose
    // byte at line offset 511 starts "1000-fffffffffffff rw-p" made Query report a bogus region at 0x1000.
    const std::uint64_t page = PageSize();
    char tmpl[] = "/tmp/rtq-XXXXXX";
    REQUIRE(mkdtemp(tmpl) != nullptr);
    const std::string root = tmpl;
    const std::string outer = root + "/" + std::string(200, 'o');
    REQUIRE(mkdir(outer.c_str(), 0700) == 0);
    const std::string dir = outer + "/d";
    REQUIRE(mkdir(dir.c_str(), 0700) == 0);
    const std::string fake = "1000-fffffffffffff rw-p 00000000 00:00 0 ";
    std::string file = dir + "/" + std::string(250 - fake.size(), 'f');  // placeholder, renamed below
    int fd = open(file.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    REQUIRE(fd >= 0);
    REQUIRE(ftruncate(fd, static_cast<off_t>(page)) == 0);
    void* m = mmap(nullptr, page, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    REQUIRE(m != MAP_FAILED);
    const auto at = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(m));

    // Find the column where the kernel prints the path for this mapping, then rename the file so that
    // the fake region text begins exactly at line offset 511 (where a 512-byte fgets splits the line).
    std::size_t path_col = 0;
    {
        std::FILE* maps = std::fopen("/proc/self/maps", "re");
        REQUIRE(maps != nullptr);
        char* line = nullptr;
        std::size_t cap = 0;
        while (getline(&line, &cap, maps) > 0) {
            unsigned long long s = 0;
            if (std::sscanf(line, "%llx-", &s) == 1 && s == at) {
                const char* p = std::strstr(line, dir.c_str());
                if (p != nullptr) path_col = static_cast<std::size_t>(p - line);
            }
        }
        std::free(line);
        std::fclose(maps);
    }
    REQUIRE(path_col != 0);
    // The file gets the fake text as its name; the directory is renamed to the length that puts the
    // name's first byte at line offset 511 (renames are visible in /proc/self/maps at once).
    const std::size_t dir_col = path_col + outer.size() + 1;  // first byte of the inner directory name
    REQUIRE(dir_col + 2 < 511);
    const std::size_t dir_len = 511 - dir_col - 1;
    REQUIRE(dir_len <= 255);
    const std::string named = dir + "/" + fake + "tail";
    REQUIRE(rename(file.c_str(), named.c_str()) == 0);
    const std::string dir2 = outer + "/" + std::string(dir_len, 'e');
    REQUIRE(rename(dir.c_str(), dir2.c_str()) == 0);
    const std::string renamed = dir2 + "/" + fake + "tail";

    RegionInfo info;
    const Status s = Query(at + page, &info);
    CHECK(s.ok() || s.err == Err::NotFound);
    if (s.ok()) CHECK(info.base >= at + page);  // the real next region, never the bogus [0x1000, 2^52)

    munmap(m, page);
    unlink(renamed.c_str());
    rmdir(dir2.c_str());
    rmdir(outer.c_str());
    rmdir(root.c_str());
}
#endif
