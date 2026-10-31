// SPDX-License-Identifier: GPL-2.0-only
// Device probe (synthetic data, no title code): GuestMemoryMap wraps a run of back-to-back guest mappings,
// i.e. several host VM regions, with one newBufferWithBytesNoCopy buffer. The runtime maps guest pages from
// one shared-memory object at scattered offsets (physical memory), so this builds exactly that: three
// MAP_FIXED|MAP_SHARED regions of one shm fd at consecutive VAs, then checks that Metal accepts the wrap,
// that a GPU read sees every region and that a GPU write across a region boundary lands in the pages.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

int main() {
    @autoreleasepool {
        const size_t page = static_cast<size_t>(getpagesize());
        const size_t seg[3] = {0x2e0000, 0xf0000, 0x30000};  // boot b31's VideoOut image pieces
        const size_t off[3] = {0x100000, 0x900000, 0x400000};
        char name[64];
        std::snprintf(name, sizeof name, "/anyps5-nocopy-%d", getpid());
        const int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0) return std::perror("shm_open"), 10;
        shm_unlink(name);
        if (ftruncate(fd, 0x1000000) != 0) return std::perror("ftruncate"), 11;
        const size_t total = seg[0] + seg[1] + seg[2];
        auto* base = static_cast<char*>(mmap(nullptr, total, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0));
        if (base == MAP_FAILED) return 12;
        for (size_t i = 0, at = 0; i < 3; at += seg[i], ++i)
            if (mmap(base + at, seg[i], PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, static_cast<off_t>(off[i])) == MAP_FAILED) return std::perror("mmap"), 13;
        for (size_t i = 0; i < total; i += 4) *reinterpret_cast<uint32_t*>(base + i) = static_cast<uint32_t>(i);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil) return std::puts("no Metal device"), 14;
        id<MTLBuffer> wrap = [device newBufferWithBytesNoCopy:base length:total options:MTLResourceStorageModeShared deallocator:nil];
        if (wrap == nil) return std::puts("FAIL: NoCopy over 3 VM regions refused"), 1;
        id<MTLBuffer> copy = [device newBufferWithLength:total options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [[device newCommandQueue] commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:wrap sourceOffset:0 toBuffer:copy destinationOffset:0 size:total];
        [blit fillBuffer:wrap range:NSMakeRange(seg[0] - page, 2 * page) value:0xab];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return std::puts("FAIL: command buffer error"), 2;
        size_t bad = 0;
        for (size_t i = 0; i < total; i += 4) bad += static_cast<const uint32_t*>(copy.contents)[i / 4] != static_cast<uint32_t>(i);
        if (bad != 0) return std::printf("FAIL: GPU read %zu mismatching words\n", bad), 3;
        for (size_t i = seg[0] - page; i < seg[0] + page; ++i)
            if (static_cast<unsigned char>(base[i]) != 0xab) return std::puts("FAIL: GPU write across the region boundary not in the pages"), 4;
        auto* second = static_cast<const unsigned char*>(mmap(nullptr, page, PROT_READ, MAP_SHARED, fd, static_cast<off_t>(off[1])));
        if (second == MAP_FAILED || second[0] != 0xab) return std::puts("FAIL: GPU write not in the shared object"), 5;
        std::puts("PASS: one NoCopy buffer over 3 host VM regions: GPU read and cross-boundary write");
        return 0;
    }
}
