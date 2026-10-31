#include "guest_fs.hpp"

#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>
#include <unistd.h>

#include "rt/mounts.hpp"

namespace prxtest {
const GuestFs& EnsureGuestFs() {
    static GuestFs fs;
    static std::once_flag once;
    std::call_once(once, [] {
        std::string tmpl = (std::filesystem::temp_directory_path() / "prx-guestfs-XXXXXX").string();
        if (!::mkdtemp(tmpl.data())) std::abort();
        fs.root = tmpl;
        fs.app0 = fs.root / "Game";
        std::filesystem::create_directories(fs.app0 / "sce_sys");
        std::filesystem::create_directories(fs.app0 / "Data" / "Paks");
        std::ofstream(fs.app0 / "sce_sys" / "param.json") << "{\"titleId\":\"TEST00000\",\"localizedParameters\":{\"defaultLanguage\":\"en-US\",\"en-US\":{\"titleName\":\"Test\"}}}";
        std::ofstream(fs.app0 / "Data" / "Paks" / "pak0.bin") << "0123456789";
        const auto config = rt::mounts::Parse("app0 = Game\nsavedata = Saves\ntemp = Temp\n", fs.root);
        rt::mounts::Apply(config);
        fs.savedata = fs.root / "Saves";
        fs.temp = fs.root / "Temp";
    });
    return fs;
}
}  // namespace prxtest
