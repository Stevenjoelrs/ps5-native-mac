// MetalRuntime completion actions and the process-wide count the AnyPS5 queue workers poll
// (device/MetalCompletions.hpp; boot b33/b34: the flip's deferred EOP interrupt never ran because nothing
// told the workers a batch completion was waiting for a reap). Needs the Metal device and the backend
// kernel library (APS5_METAL_KERNELS); a synthetic empty shader manifest, no game data.
// SPDX-License-Identifier: GPL-2.0-only
#include "TestMain.hpp"
#include "MetalCompletions.hpp"
#include "MetalRuntime.hpp"
#include "MetalWorkCounter.hpp"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/mman.h>
#include <cstring>
#include <span>
#include "GuestMemoryMap.hpp"

namespace {

using AgcDriver::Metal::MetalRuntime;
using AgcDriver::Metal::PendingCompletionActions;

// A manifest with no variants; its one library is the backend kernel library itself (no game shader).
std::string emptyManifest(const std::string& kernels) {
    static const std::string path = [&] {
        const std::string dir = "/tmp/anyps5_metal_completions_" + std::to_string(getpid());
        std::filesystem::create_directories(dir);
        std::filesystem::remove(dir + "/kernels.metallib");
        std::filesystem::create_symlink(kernels, dir + "/kernels.metallib");
        const std::string p = dir + "/variants.json";
        std::ofstream(p) << R"({"abi_version":1,"libraries":["kernels.metallib"],"variants":[]})";
        return p;
    }();
    return path;
}

std::unique_ptr<MetalRuntime> makeRuntime() {
    const char* kernels = std::getenv("APS5_METAL_KERNELS");
    if (kernels == nullptr || *kernels == '\0') throw std::runtime_error("APS5_METAL_KERNELS is not set");
    return std::make_unique<MetalRuntime>(kernels, emptyManifest(kernels));
}

void waitCompleted(MetalRuntime& r, std::uint64_t serial) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (r.CompletedSerial() < serial) {
        if (std::chrono::steady_clock::now() > until) throw std::runtime_error("batch did not complete in 10 s");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

}

TEST(completion_counted_from_submit_until_reap) {
    auto r = makeRuntime();
    const auto base = PendingCompletionActions();
    int ran = 0;
    r->AfterBatch([&] { ++ran; });
    r->AfterBatch([&] { ++ran; });
    CHECK_EQ(PendingCompletionActions(), base);  // the open batch cannot be reaped: not counted yet
    const auto serial = r->Submit();
    CHECK_EQ(PendingCompletionActions(), base + 2);
    waitCompleted(*r, serial);
    // GPU completion alone runs nothing: a CPU thread must reap, which is why the count exists.
    CHECK_EQ(ran, 0);
    CHECK_EQ(PendingCompletionActions(), base + 2);
    r->Reap();
    CHECK_EQ(ran, 2);
    CHECK_EQ(PendingCompletionActions(), base);
}

TEST(batch_without_completions_is_not_counted) {
    auto r = makeRuntime();
    const auto base = PendingCompletionActions();
    const auto serial = r->Submit();  // empty batch (AnyPS5 SubmitAndEpoch)
    CHECK_EQ(PendingCompletionActions(), base);
    waitCompleted(*r, serial);
    r->Reap();
    CHECK_EQ(PendingCompletionActions(), base);
}

TEST(throwing_completion_does_not_leave_the_count_raised) {
    auto r = makeRuntime();
    const auto base = PendingCompletionActions();
    r->AfterBatch([] { throw std::runtime_error("completion failed"); });
    const auto serial = r->Submit();
    waitCompleted(*r, serial);
    CHECK_THROWS(r->Reap());
    CHECK_EQ(PendingCompletionActions(), base);
}

TEST(runtime_teardown_runs_and_uncounts_its_completions) {
    const auto base = PendingCompletionActions();
    int ran = 0;
    {
        auto r = makeRuntime();
        r->AfterBatch([&] { ++ran; });
        r->Submit();
        r->AfterBatch([&] { ++ran; });  // still open at teardown: the destructor submits it
    }
    CHECK_EQ(ran, 2);
    CHECK_EQ(PendingCompletionActions(), base);
}

TEST(queue_work_counters_are_independent) {
    using namespace AgcDriver::Metal;
    ResetRecordedWork(0);
    ResetRecordedWork(0x20);
    CountRecordedWork(0);
    CountRecordedWork(0);
    CountRecordedWork(0x20);
    CHECK_EQ(RecordedWorkSinceSubmit(0), 2u);
    CHECK_EQ(RecordedWorkSinceSubmit(0x20), 1u);
    ResetRecordedWork(0);
    CHECK_EQ(RecordedWorkSinceSubmit(0), 0u);
    CHECK_EQ(RecordedWorkSinceSubmit(0x20), 1u);
    ResetRecordedWork(0x20);
}

// GX-BATCH-WORK-RESET: every commit of the shared batch restarts every queue's counters (before: only the submitting
// queue's, so another queue's stale count cut the next batch early at the cap).
TEST(batch_commit_resets_every_queue_work_counter) {
    using namespace AgcDriver::Metal;
    ResetRecordedWork(0);
    ResetRecordedWork(0x20);
    for (int i = 0; i < 40; ++i) CountRecordedWork(0);
    CountRecordedWork(0x20);
    NoteCarried(0x21);
    CHECK_EQ(BatchWorkSinceCommit() >= 41u, true);
    NoteBatchCommitted();  // e.g. queue 0x20's submission end committed the batch queue 0 recorded 40 draws into
    CHECK_EQ(RecordedWorkSinceSubmit(0), 0u);
    CHECK_EQ(RecordedWorkSinceSubmit(0x20), 0u);
    CHECK_EQ(CarriedSinceSubmit(0x21), 0u);
    CHECK_EQ(BatchWorkSinceCommit(), 0u);
    const auto early = earlyCapCuts.load();
    for (int i = 0; i < 5; ++i) CountRecordedWork(0);
    NoteCapCut(32);  // a cap cut of a 5-draw batch is counted as early
    for (int i = 0; i < 40; ++i) CountRecordedWork(0);
    NoteCapCut(32);
    CHECK_EQ(earlyCapCuts.load() - early, 1u);
    // MetalRuntime::Submit commits: the counters restart.
    auto r = makeRuntime();
    CountRecordedWork(0);
    CountRecordedWork(0x22);
    r->AfterBatch([] {});
    CHECK(RecordedWorkSinceSubmit(0) != 0u && RecordedWorkSinceSubmit(0x22) != 0u);
    r->Submit();
    CHECK_EQ(RecordedWorkSinceSubmit(0), 0u);
    CHECK_EQ(RecordedWorkSinceSubmit(0x22), 0u);
    CHECK_EQ(BatchWorkSinceCommit(), 0u);
}

// GX-CARRIER-SUBMIT: labels and interrupts recorded into the open batch are not counted work (the batch cap ignores
// them), but a submission that leaves them there must still submit it at its end (Metal never sets the Vulkan
// recorder's label deadline). Reset with the recorded work at every submit.
TEST(carrier_work_makes_the_submission_end_submit) {
    using namespace AgcDriver::Metal;
    ResetRecordedWork(0);
    ResetRecordedWork(0x20);
    CHECK(!SubmissionEndSubmits(false, false, RecordedWorkSinceSubmit(0), CarriedSinceSubmit(0)));
    NoteCarried(0);  // an EOP label (+ interrupt) after a cap flush, no draw since
    CHECK_EQ(RecordedWorkSinceSubmit(0), 0u);
    CHECK_EQ(CarriedSinceSubmit(0), 1u);
    CHECK_EQ(CarriedSinceSubmit(0x20), 0u);  // per queue
    CHECK(SubmissionEndSubmits(false, false, RecordedWorkSinceSubmit(0), CarriedSinceSubmit(0)));
    CHECK(!SubmissionEndSubmits(false, false, RecordedWorkSinceSubmit(0x20), CarriedSinceSubmit(0x20)));
    ClearCarried(0);  // the EOP submitted it
    CHECK_EQ(CarriedSinceSubmit(0), 0u);
    NoteCarried(0);
    CountRecordedWork(0);
    ResetRecordedWork(0);
    CHECK_EQ(CarriedSinceSubmit(0), 0u);
    CHECK_EQ(RecordedWorkSinceSubmit(0), 0u);
    CHECK(SubmissionEndSubmits(true, false, 0, 0) && SubmissionEndSubmits(false, true, 0, 0) && SubmissionEndSubmits(false, false, 1, 0));
}

// GX-LABEL-COALESCE: a label store is queued and lands at the end of its batch, or before the first later encoder
// whose guest uses overlap it (here a GPU copy that reads the label bytes); same-address labels keep their order.
TEST(label_stores_coalesce_in_order) {
    auto r = makeRuntime();
    constexpr std::size_t bytes = 1u << 20;
    void* mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(mem != MAP_FAILED);
    std::memset(mem, 0, bytes);
    const auto base = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(mem));
    const AgcDriver::Metal::GuestRange range{base, bytes, true, true, true, 1};
    r->UpdateGuestMappings(std::span(&range, 1), 1);
    auto* words = static_cast<volatile std::uint32_t*>(mem);
    const auto store = [&](std::uint64_t offset, std::uint32_t value) {
        CHECK(r->StoreLabel(base + offset, std::as_bytes(std::span(&value, 1))));
    };
    store(0, 1);
    store(0, 2);         // same address: the later value wins
    store(64, 7);        // a second label in the same window
    store(4096, 0x55);   // read by the copy below: flushed before it
    CHECK(r->Copy(base + 8192, base + 4096, 4));
    store(4096, 0x66);   // after the copy: the copy must still see 0x55
    CHECK_EQ(words[0], 0u);  // nothing lands before the batch runs
    const auto serial = r->Submit();
    waitCompleted(*r, serial);
    CHECK_EQ(words[0], 2u);
    CHECK_EQ(words[16], 7u);
    CHECK_EQ(words[2048], 0x55u);
    CHECK_EQ(words[1024], 0x66u);
    r->Reap();
    r.reset();
    munmap(mem, bytes);
}
