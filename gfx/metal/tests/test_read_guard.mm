// SPDX-License-Identifier: GPL-2.0-only
// GX-RT-RESIDENT: the page guard (device/MetalReadGuard) on this Mac, with synthetic memory (no game, no device lock).
// The "write-back" is what the device records: a GPU store through a bytesNoCopy buffer that already wraps the pages.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "MetalReadGuard.hpp"
#include "TestMain.hpp"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

using AgcDriver::Metal::ReadGuard;

namespace {
struct Arena {
    std::size_t page = static_cast<std::size_t>(getpagesize());
    std::size_t bytes = 16 * page;
    unsigned char* base = nullptr;
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLBuffer> wrap = nil;
    Arena() {
        char name[64];
        std::snprintf(name, sizeof name, "/anyps5-guard-%d", getpid());
        const int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        shm_unlink(name);
        ftruncate(fd, static_cast<off_t>(bytes));
        base = static_cast<unsigned char*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        close(fd);
        std::memset(base, 0x11, bytes);
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        wrap = [device newBufferWithBytesNoCopy:base length:bytes options:MTLResourceStorageModeShared deallocator:nil];
    }
    ~Arena() { munmap(base, bytes); }
    std::uintptr_t at(std::size_t pageIndex) const { return reinterpret_cast<std::uintptr_t>(base) + pageIndex * page; }
    // The GPU retile of a resident target: fills [first, last) pages with `value` through the existing wrap.
    void gpuFill(std::size_t first, std::size_t last, unsigned char value) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit fillBuffer:wrap range:NSMakeRange(first * page, (last - first) * page) value:value];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }
};

// Resolver state for the tests (the device's resolution: write back, wait, release).
struct Resolution {
    Arena* arena = nullptr;
    std::uint64_t owner = 0;
    std::size_t first = 0, last = 0;
    bool resolve = true;
    std::atomic<int> calls{0};
    std::atomic<int> writes{0};
};
Resolution g;

void Resolve(void*, const ReadGuard::Fault& f) {
    g.calls.fetch_add(1);
    if (f.access == ReadGuard::Access::Write) g.writes.fetch_add(1);
    if (!g.resolve) return;
    g.arena->gpuFill(g.first, g.last, 0xab);  // the retile lands...
    ReadGuard::Get().Release(g.owner);        // ...then the guard goes
}

ReadGuard& Guard() {
    auto& guard = ReadGuard::Get();
    static const bool started = guard.Start();
    CHECK(started);
    guard.SetResolver(&Resolve, nullptr);
    return guard;
}
}

TEST(GuardWrapCreatedOverNonWritablePagesDropsGpuStores) {
    // The Metal behaviour behind the first resident boot's hang: a NoCopy buffer created while a page of it is
    // PROT_READ is accepted, but every GPU store to the WHOLE buffer is silently dropped. Over PROT_NONE it is refused.
    Arena a;
    ::mprotect(a.base + 4 * a.page, a.page, PROT_NONE);
    id<MTLBuffer> refused = [a.device newBufferWithBytesNoCopy:a.base length:a.bytes options:MTLResourceStorageModeShared deallocator:nil];
    CHECK(refused == nil);
    ::mprotect(a.base + 4 * a.page, a.page, PROT_READ);
    id<MTLBuffer> readOnly = [a.device newBufferWithBytesNoCopy:a.base length:a.bytes options:MTLResourceStorageModeShared deallocator:nil];
    ::mprotect(a.base + 4 * a.page, a.page, PROT_READ | PROT_WRITE);
    CHECK(readOnly != nil);
    id<MTLCommandBuffer> cb = [a.queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit fillBuffer:readOnly range:NSMakeRange(0, a.bytes) value:0xcd];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted);  // no error reported...
    if (a.base[0] == 0xcd) std::cout << "  note: this Metal keeps GPU stores through a wrap made over PROT_READ pages\n";
    else CHECK_EQ(static_cast<int>(a.base[0]), 0x11);  // ...and the stores are gone, even on read-write pages
}

TEST(GuardWrapThroughAliasKeepsGuestPagesGuarded) {
    // A window over guarded pages is wrapped through a private alias of the same pages with their pre-guard
    // protection: GPU stores land in the guest pages, the guest addresses stay PROT_NONE throughout.
    auto& guard = Guard();
    Arena a;
    CHECK(guard.Guard(100, a.at(2), a.at(6)));
    bool failed = true;
    CHECK_EQ(guard.CreateWrapAlias(a.at(8), a.at(16), &failed), std::uintptr_t{0});  // no guarded page: wrap the guest VA
    CHECK(!failed);
    const auto alias = guard.CreateWrapAlias(a.at(0), a.at(16), &failed);
    CHECK(!failed && alias != 0);
    __block bool released = false;
    const auto bytes = a.bytes;
    id<MTLBuffer> wrap = [a.device newBufferWithBytesNoCopy:reinterpret_cast<void*>(alias) length:a.bytes options:MTLResourceStorageModeShared deallocator:^(void* p, NSUInteger) {
        ReadGuard::ReleaseWrapAlias(reinterpret_cast<std::uintptr_t>(p), bytes);
        released = true;
    }];
    CHECK(wrap != nil);
    id<MTLCommandBuffer> cb = [a.queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit fillBuffer:wrap range:NSMakeRange(0, a.bytes) value:0xab];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(guard.PageHeld(a.at(3)));  // still guarded: no unguarded instant
    bool readable = false, writable = false;
    std::uintptr_t end = 0;
    CHECK(guard.LogicalProtection(a.at(2), a.at(16), &readable, &writable, &end));
    CHECK(readable && writable);
    CHECK_EQ(end, a.at(6));
    guard.Release(100);
    CHECK_EQ(static_cast<int>(a.base[0]), 0xab);
    CHECK_EQ(static_cast<int>(a.base[3 * a.page]), 0xab);  // through the alias into the guarded pages
    CHECK_EQ(static_cast<int>(a.base[15 * a.page]), 0xab);
    wrap = nil;
    CHECK(released);
}

TEST(GuardWrapAliasCoversUnguardedNonWritablePages) {
    // GX-RT-NATIVE: with the host scan, a page outside the guard that is not read-write (PROT_READ here) is aliased
    // read-write as well: the wrap keeps GPU stores on every page, the guest page keeps its protection. Without the
    // scan nothing is held, so the caller would wrap the guest VA (and Metal would drop every store).
    auto& guard = Guard();
    Arena a;
    ::mprotect(a.base + 5 * a.page, a.page, PROT_READ);
    bool failed = true;
    ReadGuard::WrapScan scan;
    CHECK_EQ(guard.CreateWrapAlias(a.at(0), a.at(16), &failed, false, &scan), std::uintptr_t{0});
    CHECK(!failed);
    const auto alias = guard.CreateWrapAlias(a.at(0), a.at(16), &failed, true, &scan);
    CHECK(!failed && alias != 0);
    CHECK_EQ(scan.otherPages, std::size_t{1});
    CHECK_EQ(scan.firstOther, a.at(5));
    CHECK_EQ(scan.otherProtection, PROT_READ);
    CHECK_EQ(scan.heldPages, std::size_t{0});
    id<MTLBuffer> wrap = [a.device newBufferWithBytesNoCopy:reinterpret_cast<void*>(alias) length:a.bytes options:MTLResourceStorageModeShared deallocator:nil];
    CHECK(wrap != nil);
    id<MTLCommandBuffer> cb = [a.queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit fillBuffer:wrap range:NSMakeRange(0, a.bytes) value:0xab];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK_EQ(static_cast<int>(a.base[0]), 0xab);
    CHECK_EQ(static_cast<int>(a.base[5 * a.page]), 0xab);
    CHECK_EQ(static_cast<int>(a.base[15 * a.page]), 0xab);
    wrap = nil;
    ReadGuard::ReleaseWrapAlias(alias, a.bytes);
    ::mprotect(a.base + 5 * a.page, a.page, PROT_READ | PROT_WRITE);
}

TEST(GuardStoreAfterTheRetileNeverBefore) {
    // The recycled-memory case: a target over pages 4..8 is parked (guarded); the guest stores a command buffer
    // header into page 5. The store faults, the retile lands, the guard goes, then the store is retried.
    auto& guard = Guard();
    Arena a;
    g.arena = &a;
    g.owner = 1;
    g.first = 4;
    g.last = 8;
    g.resolve = true;
    g.calls = 0;
    g.writes = 0;
    CHECK(guard.Guard(1, a.at(4), a.at(8)));
    volatile unsigned char* cpu = a.base + 5 * a.page + 16;
    *cpu = 0x50;  // faults; resolved; retried
    CHECK_EQ(static_cast<int>(*cpu), 0x50);
    CHECK_EQ(static_cast<int>(a.base[5 * a.page]), 0xab);   // the rest of the page holds the retile
    CHECK_EQ(static_cast<int>(a.base[4 * a.page]), 0xab);
    CHECK_EQ(static_cast<int>(a.base[3 * a.page]), 0x11);   // outside the target: untouched
    CHECK_EQ(g.calls.load(), 1);
    CHECK_EQ(g.writes.load(), 1);  // ESR WnR: a store
    CHECK(!guard.Holds(1));
    // Nothing is pending any more: no later retile can land over the stored byte.
    CHECK(guard.OwnersOf(a.at(4), a.at(8)).empty());
}

TEST(GuardReadSeesTheWrittenBackBytes) {
    auto& guard = Guard();
    Arena a;
    g.arena = &a;
    g.owner = 2;
    g.first = 8;
    g.last = 12;
    g.resolve = true;
    g.calls = 0;
    g.writes = 0;
    CHECK(guard.Guard(2, a.at(8), a.at(12)));
    const volatile unsigned char* cpu = a.base + 9 * a.page;
    CHECK_EQ(static_cast<int>(*cpu), 0xab);
    CHECK_EQ(g.calls.load(), 1);
    CHECK_EQ(g.writes.load(), 0);
}

TEST(GuardFallbackPeekThenBreak) {
    // No resolution possible (the faulting thread holds the device lock): a read peeks (stale, store still trapped),
    // a store breaks the owner (its results are dropped, never retiled over the store).
    auto& guard = Guard();
    Arena a;
    g.arena = &a;
    g.owner = 3;
    g.resolve = false;
    CHECK(guard.Guard(3, a.at(1), a.at(3)));
    const auto peeks = guard.Counters().peeks.load();
    const volatile unsigned char* r = a.base + a.page;
    CHECK_EQ(static_cast<int>(*r), 0x11);
    CHECK_EQ(guard.Counters().peeks.load(), peeks + 1);
    CHECK(guard.Holds(3));
    volatile unsigned char* w = a.base + a.page + 8;
    *w = 0x77;
    CHECK_EQ(static_cast<int>(*w), 0x77);
    CHECK(!guard.Holds(3));
    const auto broken = guard.TakeBroken();
    CHECK_EQ(broken.size(), std::size_t{1});
    CHECK_EQ(broken[0], std::uint64_t{3});
    g.resolve = true;
}

TEST(GuardInvalidatedByAMappingMutation) {
    // The runtime re-protects a guarded page (guest mprotect): the page is forgotten, never restored, and the owner is
    // broken (its write-back must be discarded: the bytes may change without a fault now).
    auto& guard = Guard();
    Arena a;
    CHECK(guard.Guard(4, a.at(10), a.at(14)));
    guard.Invalidate(a.at(10), a.at(14));  // reported, but protection unchanged: still ours
    CHECK(guard.Holds(4));
    CHECK(guard.TakeBroken().empty());
    ::mprotect(reinterpret_cast<void*>(a.at(11)), a.page, PROT_READ);  // the mutation
    guard.Invalidate(a.at(11), a.at(12));
    CHECK(!guard.Holds(4));
    const auto broken = guard.TakeBroken();
    CHECK_EQ(broken.size(), std::size_t{1});
    // The mutated page keeps the mutation's protection (read-only), the others got theirs back.
    a.base[10 * a.page] = 1;
    CHECK_EQ(static_cast<int>(a.base[11 * a.page]), 0x11);
}

TEST(GuardNestedOwnersShareAPage) {
    auto& guard = Guard();
    Arena a;
    CHECK(guard.Guard(5, a.at(2), a.at(4)));
    CHECK(guard.Guard(6, a.at(3), a.at(5)));
    guard.Release(5);
    CHECK(guard.PageHeld(a.at(3)));   // still held by 6
    CHECK(!guard.PageHeld(a.at(2)));
    a.base[2 * a.page] = 2;           // released page writable again
    guard.Release(6);
    CHECK(!guard.PageHeld(a.at(3)));
    CHECK(!guard.AnyGuarded(a.at(0), a.at(16)));
    CHECK(!guard.HandleForTest({a.at(3), 0, 0, ReadGuard::Access::Read}));  // not ours: the signal path's
}

// GX-HOSTWRITE-PIN: while a host call writes a range (GuestArena Begin..EndHostWrite) no new guard is armed over any of
// its pages, including a target that only shares a page with it; pins nest and an unknown Unpin is a no-op.
TEST(GuardRefusedOverAPinnedHostWrite) {
    auto& guard = Guard();
    Arena a;
    const auto before = guard.Counters().pinRefusals.load();
    guard.Pin(a.at(6) + 100, a.at(6) + 200);                // a read() buffer inside page 6
    guard.Pin(a.at(6) + 100, a.at(6) + 200);                // the same range twice (readv)
    CHECK_EQ(guard.Pins(), std::size_t{2});
    CHECK(!guard.Guard(7, a.at(5), a.at(6) + 64));          // a target ending inside page 6: refused
    CHECK(!guard.Holds(7));
    CHECK(guard.Guard(8, a.at(8), a.at(10)));               // other pages: armed
    guard.Unpin(a.at(1), a.at(2));                          // never pinned: no-op
    guard.Unpin(a.at(6) + 100, a.at(6) + 200);
    CHECK(!guard.Guard(7, a.at(5), a.at(6) + 64));          // one pin left
    guard.Unpin(a.at(6) + 100, a.at(6) + 200);
    CHECK_EQ(guard.Pins(), std::size_t{0});
    CHECK(guard.Guard(7, a.at(5), a.at(6) + 64));
    CHECK_EQ(guard.Counters().pinRefusals.load() - before, 2u);
    guard.Release(7);
    guard.Release(8);
    guard.Pin(a.at(0), a.at(1));
    guard.ClearPins();
    CHECK_EQ(guard.Pins(), std::size_t{0});
}
