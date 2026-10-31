// SPDX-License-Identifier: GPL-2.0-only
// GX-LABEL-KERNEL / GX-LABEL-MERGE / GX-BATCH-WHY on the Metal device (synthetic guest memory, no game): the labels of one
// flush are stored by one single-thread dispatch (more labels than one dispatch's op table included), a label the next
// queued label covers is dropped without changing what the guest reads, a GPU reader recorded after a label in the same
// batch still reads the label's value (the mid-batch flush), and the batch-end bookkeeping helpers.
#include "TestMain.hpp"
#include "MetalRuntime.hpp"
#include "MetalCompletions.hpp"
#include "MetalWorkCounter.hpp"
#include "GuestMemoryMap.hpp"
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace {
using AgcDriver::Metal::MetalRuntime;

std::string labelManifest(const std::string& kernels) {
    static const std::string path = [&] {
        const std::string dir = std::filesystem::temp_directory_path().string() + "/anyps5_labels_" + std::to_string(getpid());
        std::filesystem::create_directories(dir);
        std::filesystem::remove(dir + "/kernels.metallib");
        std::filesystem::create_symlink(kernels, dir + "/kernels.metallib");
        const std::string p = dir + "/variants.json";
        std::ofstream(p) << R"({"abi_version":1,"libraries":["kernels.metallib"],"variants":[]})";
        return p;
    }();
    return path;
}

struct Fixture {
    std::size_t page = static_cast<std::size_t>(getpagesize());
    std::size_t bytes = 16 * page;
    void* mem = nullptr;
    std::uint64_t base = 0;
    std::unique_ptr<MetalRuntime> rt;
    Fixture() {
        const char* kernels = std::getenv("APS5_METAL_KERNELS");
        if (kernels == nullptr || *kernels == '\0') throw std::runtime_error("APS5_METAL_KERNELS is not set");
        rt = std::make_unique<MetalRuntime>(kernels, labelManifest(kernels));
        mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        base = reinterpret_cast<std::uint64_t>(mem);
        std::memset(mem, 0xee, bytes);
        const AgcDriver::Metal::GuestRange range{base, bytes, true, true, true, 1};
        rt->UpdateGuestMappings(std::span(&range, 1), 1);
    }
    ~Fixture() {
        rt.reset();
        munmap(mem, bytes);
    }
    bool store(std::uint64_t at, std::uint64_t value) { return rt->StoreLabel(at, std::as_bytes(std::span(&value, 1))); }
    std::uint64_t read(std::uint64_t at) const {
        std::uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(at), 8);
        return v;
    }
    void waitAll() {
        if (rt->BatchOpen()) rt->Submit();
        const auto serial = rt->LastSubmittedSerial();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (rt->CompletedSerial() < serial) {
            if (std::chrono::steady_clock::now() > until) throw std::runtime_error("batch did not complete in 10 s");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        rt->Reap();
    }
};
}  // namespace

TEST(label_kernel_stores_every_label_of_a_flush_including_more_than_one_op_table) {
    Fixture f;
    // 400 labels: more than one dispatch's 170-op table, so the flush splits into ordered chunks.
    constexpr int Count = 400;
    for (int i = 0; i < Count; ++i) CHECK(f.store(f.base + static_cast<std::uint64_t>(i) * 16, 0x1000ull + static_cast<std::uint64_t>(i)));
    CHECK_EQ(f.read(f.base), 0xeeeeeeeeeeeeeeeeull);  // queued, not stored yet
    f.waitAll();
    if (std::getenv("APS5_NO_LABEL_KERNEL") == nullptr && std::getenv("APS5_NO_LABEL_COALESCE") == nullptr) CHECK(f.rt->LabelKernelBuilt());  // the flush went through the kernel
    for (int i = 0; i < Count; ++i) CHECK_EQ(f.read(f.base + static_cast<std::uint64_t>(i) * 16), 0x1000ull + static_cast<std::uint64_t>(i));
    CHECK_EQ(f.read(f.base + 8), 0xeeeeeeeeeeeeeeeeull);  // bytes between the labels untouched
}

TEST(label_merge_keeps_the_last_value_and_never_merges_across_another_label) {
    Fixture f;
    const auto a = f.base + f.page, b = f.base + 2 * f.page, c = f.base + 3 * f.page;
    CHECK(f.store(a, 1));
    CHECK(f.store(a, 2));  // covers the previous one: merged
    CHECK(f.store(b, 3));
    CHECK(f.store(c, 4));
    CHECK(f.store(b, 5));  // not adjacent to b=3 (c in between): both kept
    // A wider label covering a narrower adjacent one.
    const std::array<std::uint32_t, 1> narrow{0x11111111u};
    CHECK(f.rt->StoreLabel(c + 64, std::as_bytes(std::span(narrow))));
    const std::array<std::uint32_t, 4> wide{0x22222222u, 0x33333333u, 0x44444444u, 0x55555555u};
    CHECK(f.rt->StoreLabel(c + 64, std::as_bytes(std::span(wide))));
    f.waitAll();
    CHECK_EQ(f.read(a), std::uint64_t{2});
    CHECK_EQ(f.read(b), std::uint64_t{5});
    CHECK_EQ(f.read(c), std::uint64_t{4});
    std::array<std::uint32_t, 4> got{};
    std::memcpy(got.data(), reinterpret_cast<const void*>(c + 64), sizeof got);
    CHECK(got == wide);
}

TEST(label_read_by_a_later_gpu_copy_of_the_same_batch_is_flushed_first) {
    Fixture f;
    const auto label = f.base + 4 * f.page, copy = f.base + 5 * f.page;
    CHECK(f.store(label, 0xabcdef0123456789ull));
    CHECK(f.store(label + 8, 0x0123456789abcdefull));
    // A precise GPU read of the label's bytes recorded after it, in the same batch: the queued labels land first.
    CHECK(f.rt->Copy(copy, label, 16));
    CHECK(f.store(label, 7));  // and a later label still lands after the copy read the earlier value
    f.waitAll();
    CHECK_EQ(f.read(copy), 0xabcdef0123456789ull);
    CHECK_EQ(f.read(copy + 8), 0x0123456789abcdefull);
    CHECK_EQ(f.read(label), std::uint64_t{7});
    CHECK_EQ(AgcDriver::Metal::BatchesInFlight(), std::uint64_t{0});
}

TEST(label_from_a_gpu_buffer_lands_in_order_behind_staged_labels) {
    Fixture f;
    auto* device = f.rt->Device();
    AgcDriver::Metal::Ref<MTL::Buffer> source(device->newBuffer(64, MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeTracked));
    CHECK(static_cast<bool>(source));
    for (std::uint32_t i = 0; i < 16; ++i) static_cast<std::uint32_t*>(source->contents())[i] = 0xc0de0000u + i;
    const auto at = f.base + 6 * f.page;
    CHECK(f.store(at, 1));
    CHECK(f.rt->StoreLabelFrom(at + 16, source.get(), 8, 32));
    std::array<std::byte, 32> block{};
    std::memset(block.data(), 0x5a, block.size());
    CHECK(f.rt->StoreLabelPatched(at + 64, block, 8, source.get(), 0));
    f.waitAll();
    CHECK_EQ(f.read(at), std::uint64_t{1});
    for (std::uint32_t i = 0; i < 8; ++i) {
        std::uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(at + 16 + 4 * i), 4);
        CHECK_EQ(v, 0xc0de0002u + i);
    }
    CHECK_EQ(f.read(at + 64), 0x5a5a5a5a5a5a5a5aull);
    CHECK_EQ(f.read(at + 72), (std::uint64_t{0xc0de0001u} << 32) | 0xc0de0000u);  // the 8 patched bytes from source + 0
    CHECK_EQ(f.read(at + 80), 0x5a5a5a5a5a5a5a5aull);
}

TEST(batch_end_scope_keeps_the_outermost_reason) {
    using AgcDriver::Metal::BatchEnd;
    using AgcDriver::Metal::BatchEndScope;
    CHECK(AgcDriver::Metal::batchEndReason == BatchEnd::Other);
    {
        const BatchEndScope outer(BatchEnd::Cap);
        CHECK(AgcDriver::Metal::batchEndReason == BatchEnd::Cap);
        {
            const BatchEndScope inner(BatchEnd::CpuWait);
            CHECK(AgcDriver::Metal::batchEndReason == BatchEnd::Cap);
        }
        CHECK(AgcDriver::Metal::batchEndReason == BatchEnd::Cap);
    }
    CHECK(AgcDriver::Metal::batchEndReason == BatchEnd::Other);
    {
        const BatchEndScope only(BatchEnd::Drain);
        CHECK(AgcDriver::Metal::batchEndReason == BatchEnd::Drain);
    }
    CHECK(AgcDriver::Metal::batchEndReason == BatchEnd::Other);
}

TEST(label_flush_cpu_cost_bench) {
    // APS5_LABEL_BENCH=1 prints the CPU cost of recording + submitting batches of labels (run it once with and once
    // without APS5_NO_LABEL_KERNEL=1); skipped otherwise.
    if (std::getenv("APS5_LABEL_BENCH") == nullptr) return;
    Fixture f;
    constexpr int Batches = 400, PerBatch = 17;
    std::array<std::byte, 256> block{};
    const auto run = [&] {
        const auto start = std::chrono::steady_clock::now();
        for (int b = 0; b < Batches; ++b) {
            for (int i = 0; i < PerBatch; ++i) CHECK(f.store(f.base + static_cast<std::uint64_t>(i) * 512, static_cast<std::uint64_t>(b * 100 + i)));
            CHECK(f.rt->StoreLabel(f.base + 12 * f.page, block));
            f.rt->Submit();
        }
        const auto us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
        f.waitAll();
        const auto all = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
        return std::make_pair(us, all);
    };
    run();  // warm-up: pipeline build, staging ring
    const auto [us, all] = run();
    std::printf("[label-bench] %s: %d batches x %d labels: %.1f us per batch, %.2f us per label (record + submit, CPU); %.1f us per batch until all completed\n",
                std::getenv("APS5_NO_LABEL_KERNEL") != nullptr ? "per-label blit encoders" : "label kernel", Batches, PerBatch + 1, us / Batches, us / (Batches * (PerBatch + 1)), all / Batches);
    CHECK_EQ(f.read(f.base), static_cast<std::uint64_t>((Batches - 1) * 100));
}
