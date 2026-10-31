// Guest mounts and path resolution (prx/libc/src/GuestPaths.cpp, rt/mounts.hpp).
#include <fstream>
#include <stdexcept>

#include "guest_fs.hpp"
#include "minitest.hpp"
#include "prx/libc/include/FilesystemError.hpp"
#include "prx/libc/include/General.hpp"
#include "rt/mounts.hpp"

namespace fs = std::filesystem;

static bool Throws(std::string_view text) {
    try {
        rt::mounts::Parse(text, "/base");
    } catch (const std::runtime_error&) {
        return true;
    }
    return false;
}

TEST(paths_config_parse) {
    const auto c = rt::mounts::Parse("# game\n app0 = /Volumes/x/PPSA10112-app \nsavedata=saves # comment\ntemp = /tmp/t\n\n", "/base");
    CHECK(c.app0 == "/Volumes/x/PPSA10112-app");
    CHECK(c.savedata == "/base/saves");
    CHECK(c.temp == "/tmp/t");
    CHECK(c.download0.empty());
    CHECK(Throws("app0 = /a\nsavedata = /b\n"));                           // temp missing
    CHECK(Throws("app0 = /a\nsavedata = /b\ntemp = /c\nfoo = /d\n"));      // unknown key
    CHECK(Throws("app0 = /a\napp0 = /b\nsavedata = /b\ntemp = /c\n"));     // duplicate
    CHECK(Throws("app0\nsavedata = /b\ntemp = /c\n"));                     // no '='
    CHECK(Throws("app0 = \nsavedata = /b\ntemp = /c\n"));                  // empty value
}

TEST(paths_apply_rejects_missing_game_directory) {
    rt::mounts::Config c;
    c.app0 = "/nonexistent/prx-test-game";
    c.savedata = "/tmp/x";
    c.temp = "/tmp/y";
    bool threw = false;
    try { rt::mounts::Apply(c); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
}

TEST(paths_app0_resolves_into_the_configured_game_directory) {
    const auto& g = prxtest::EnsureGuestFs();
    CHECK(rt::mounts::Configured());
    fs::path p;
    REQUIRE(ResolvePathError_nid_no_patch("/app0/sce_sys/param.json", p) == 0);
    CHECK(fs::equivalent(p, g.app0 / "sce_sys" / "param.json"));
    // Case-insensitive fallback (case-sensitive host volumes), and the mount name itself.
    REQUIRE(ResolvePathError_nid_no_patch("/APP0/data/PAKS/Pak0.BIN", p) == 0);
    CHECK(fs::equivalent(p, g.app0 / "Data" / "Paks" / "pak0.bin"));
    REQUIRE(ResolvePathError_nid_no_patch("/app0", p) == 0);
    CHECK(fs::equivalent(p, g.app0));
    REQUIRE(ResolvePathError_nid_no_patch("/temp0/a.txt", p) == 0);
    CHECK(p.parent_path() == fs::weakly_canonical(g.temp));
}

TEST(paths_outside_every_mount_are_enoent) {
    prxtest::EnsureGuestFs();
    fs::path p;
    CHECK(ResolvePathError_nid_no_patch("/etc/passwd", p) == 2);
    CHECK(ResolvePathError_nid_no_patch("/", p) == 2);
    CHECK(ResolvePathError_nid_no_patch("/app0/../etc/passwd", p) == 2);       // '..' stays in the guest namespace
    CHECK(ResolvePathError_nid_no_patch("/app0/../../../../etc", p) == 2);
    CHECK(ResolvePathError_nid_no_patch("/app0x/file", p) == 2);               // whole components only
}

TEST(paths_app0_is_read_only) {
    const auto& g = prxtest::EnsureGuestFs();
    fs::path p;
    CHECK(ResolveWritablePathError_nid_no_patch("/app0/new.txt", p, GuestWriteIntent::Replace) == 30);
    CHECK(ResolveWritablePathError_nid_no_patch("/app0/new.txt", p) == 2);  // must exist (unlink etc.): ENOENT first (review P-1)
    CHECK(ResolveWritablePathError_nid_no_patch("/app0/sce_sys/param.json", p) == 30);
    CHECK(ResolveWritablePathError_nid_no_patch("/temp0/new.txt", p) == 0);
    CHECK(GuestPathIsReadOnly_nid_no_patch(g.app0 / "x"));
    CHECK(!GuestPathIsReadOnly_nid_no_patch(g.temp / "x"));
    // The read-only mount cannot be replaced or removed by a library alias.
    bool threw = false;
    try { AddPathAlias_nid_no_patch("/app0", g.temp.c_str()); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    RemovePathAlias_nid_no_patch("app0");
    CHECK(ResolvePathError_nid_no_patch("/app0/sce_sys", p) == 0);
}

TEST(paths_savedata_alias_and_block) {
    const auto& g = prxtest::EnsureGuestFs();
    fs::create_directories(g.savedata / "slot0");
    AddPathAlias_nid_no_patch("/savedata0", (g.savedata / "slot0").c_str());
    fs::path p;
    REQUIRE(ResolveWritablePathError_nid_no_patch("/savedata0/game.sav", p) == 0);
    CHECK(p == g.savedata / "slot0" / "game.sav");
    BlockPathAlias_nid_no_patch("savedata0");
    CHECK(ResolvePathError_nid_no_patch("/savedata0/game.sav", p) == 2);
}

TEST(paths_working_directory_is_a_guest_path) {
    const auto& g = prxtest::EnsureGuestFs();
    CHECK(SetWorkingDirectory_nid_no_patch("/etc") == 2);
    REQUIRE(SetWorkingDirectory_nid_no_patch("/app0/sce_sys") == 0);
    CHECK(GuestWorkingDirectory_nid_no_patch() == "/app0/sce_sys");
    fs::path p;
    REQUIRE(ResolvePathError_nid_no_patch("param.json", p) == 0);
    CHECK(fs::equivalent(p, g.app0 / "sce_sys" / "param.json"));
    REQUIRE(ResolvePathError_nid_no_patch("../Data/Paks/pak0.bin", p) == 0);
    CHECK(SetWorkingDirectory_nid_no_patch("param.json") == 20);
    REQUIRE(SetWorkingDirectory_nid_no_patch("/") != 0);   // "/" is not a mount
    REQUIRE(SetWorkingDirectory_nid_no_patch("/app0") == 0);
}
