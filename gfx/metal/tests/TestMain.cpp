// SPDX-License-Identifier: GPL-2.0-only
#include "TestMain.hpp"
#include <cstring>
#include <exception>

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int failed = 0, ran = 0;
    for (const auto& c : MetalTests::Registry()) {
        if (filter && std::strstr(c.name, filter) == nullptr) continue;
        ++ran;
        try {
            c.body();
            std::cout << "PASS " << c.name << "\n";
        } catch (const MetalTests::Failure& f) {
            ++failed;
            std::cout << "FAIL " << c.name << ": " << f.message << "\n";
        } catch (const std::exception& e) {
            ++failed;
            std::cout << "FAIL " << c.name << ": unexpected exception: " << e.what() << "\n";
        }
    }
    std::cout << ran << " test(s), " << MetalTests::Checks() << " check(s), " << failed << " failure(s)\n";
    return failed == 0 && ran > 0 ? 0 : 1;
}
