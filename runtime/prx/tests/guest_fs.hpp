// Test fixture: a throw-away guest filesystem (app0 with a few files, savedata, temp) applied through
// rt::mounts once per test process. Paths are host paths below a fresh mkdtemp directory.
#pragma once
#include <filesystem>

namespace prxtest {
struct GuestFs {
    std::filesystem::path root, app0, savedata, temp;
};
const GuestFs& EnsureGuestFs();
}  // namespace prxtest
