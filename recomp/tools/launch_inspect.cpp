// Inspect the native launch staging path against one eboot and zero or more
// decrypted provider images. This deliberately stops after linking: a missing
// translated entry is reported by the caller rather than falling back to
// executing x86-64 bytes.
#include "Launcher.hpp"

#include <cstdio>
#include <exception>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: recomp_launch_inspect eboot.elf [provider.esbak ...]\n");
        return 2;
    }
    try {
        auto session = recomp::LaunchSession::load(argv[1]);
        for (int i = 2; i < argc; ++i) session.addProvider(argv[i]);
        const auto report = session.link();
        std::printf("entry=0x%llx imports=%zu exports=%zu providers=%d applied=%zu unresolved=%zu missing=%zu mapped=%zu\n",
                    static_cast<unsigned long long>(session.entryAddress()), session.image().imports().size(),
                    session.image().exports().size(), argc - 2, report.applied, report.unresolved,
                    report.missing.size(), session.mappedImage().mappedSize());
        return report.unresolved == 0 ? 0 : 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "recomp_launch_inspect: %s\n", e.what());
        return 3;
    }
}
