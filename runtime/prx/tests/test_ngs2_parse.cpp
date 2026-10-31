// AnyPS5 libSceNgs2.native/tests/Ngs2Parse.cpp (GPL-2.0, commit 5507642), run against the port (port edits marked "port:"): its
// main() runs in a forked child (ngs2/RunAnyPs5Main.hpp).
#include <cstdlib>
// The AnyPS5 test sources are kept verbatim; their style warnings are not errors here.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wrange-loop-construct"
#define main Ngs2ParseMain
#include "ngs2/Ngs2Parse.cpp"
#undef main
#pragma GCC diagnostic pop
#include "minitest.hpp"
#include "ngs2/RunAnyPs5Main.hpp"
#include "guest_fs.hpp"

TEST(ngs2_anyps5_parse) {
    // The test writes its waveform files below /temp0.
    CHECK(RunAnyPs5Main(Ngs2ParseMain, [] { prxtest::EnsureGuestFs(); }));
}
