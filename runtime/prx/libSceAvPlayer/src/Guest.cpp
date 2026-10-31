// libSceAvPlayer: the title's replacement callbacks and the player's guest threads (see AvPlayer.hpp).
// Port addition: AnyPS5 called the replacement callbacks as host function pointers from host threads; here
// guest functions run through rt::guest::Call, on threads the bridge knows as guest threads.
#include "prx/libSceAvPlayer/include/AvPlayer.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

#include "platform/memory.hpp"
#include "prx/libc/include/GuestHeap.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "rt/guest_call.hpp"

namespace AvPlayer {

GuestMemory::GuestMemory(const AvPlayerMemAllocator& replacement) : guest(replacement) {
    guestGeneral = replacement.allocate != nullptr && replacement.deallocate != nullptr;
    guestTexture = replacement.allocate_texture != nullptr && replacement.deallocate_texture != nullptr;
}

void* GuestMemory::Allocate(std::uint32_t alignment, std::uint32_t size) const {
    if (!guestGeneral) return GuestHeap::GuestHeapAlign_nid_postfix(std::max<std::uint32_t>(alignment, 16), size);
    return reinterpret_cast<void*>(rt::guest::Call("AvPlayer memory replacement allocate", rt::guest::Fn(guest.allocate),
                                                   {rt::guest::Arg(guest.object_ptr), alignment, size}));
}

void GuestMemory::Deallocate(void* memory) const {
    if (!guestGeneral) {
        GuestHeap::GuestHeapFree_nid_postfix(memory);
        return;
    }
    rt::guest::Call("AvPlayer memory replacement deallocate", rt::guest::Fn(guest.deallocate), {rt::guest::Arg(guest.object_ptr), rt::guest::Arg(memory)});
}

void* GuestMemory::AllocateTexture(std::uint32_t alignment, std::uint32_t size) const {
    if (!guestTexture) return GuestHeap::GuestHeapAlignForGpu_nid_postfix(std::max<std::uint32_t>(alignment, 16), size);
    return reinterpret_cast<void*>(rt::guest::Call("AvPlayer memory replacement allocate_texture", rt::guest::Fn(guest.allocate_texture),
                                                   {rt::guest::Arg(guest.object_ptr), alignment, size}));
}

void GuestMemory::DeallocateTexture(void* memory) const {
    if (!guestTexture) {
        GuestHeap::GuestHeapFree_nid_postfix(memory);
        return;
    }
    rt::guest::Call("AvPlayer memory replacement deallocate_texture", rt::guest::Fn(guest.deallocate_texture),
                    {rt::guest::Arg(guest.object_ptr), rt::guest::Arg(memory)});
}

GuestFile::GuestFile(const AvPlayerFileReplacement& replacement) {
    present = replacement.open && replacement.close && replacement.read_offset && replacement.size;
    if (present) guest = replacement;
}

std::int32_t GuestFile::Open(const char* path) const {
    return static_cast<std::int32_t>(rt::guest::Call("AvPlayer file replacement open", rt::guest::Fn(guest.open), {rt::guest::Arg(guest.object_ptr), rt::guest::Arg(path)}));
}

std::int32_t GuestFile::Close() const {
    return static_cast<std::int32_t>(rt::guest::Call("AvPlayer file replacement close", rt::guest::Fn(guest.close), {rt::guest::Arg(guest.object_ptr)}));
}

std::int32_t GuestFile::ReadOffset(std::uint8_t* buffer, std::uint64_t position, std::uint32_t length) const {
    return static_cast<std::int32_t>(rt::guest::Call("AvPlayer file replacement readOffset", rt::guest::Fn(guest.read_offset),
                                                     {rt::guest::Arg(guest.object_ptr), rt::guest::Arg(buffer), position, length}));
}

std::uint64_t GuestFile::Size() const {
    return rt::guest::Call("AvPlayer file replacement size", rt::guest::Fn(guest.size), {rt::guest::Arg(guest.object_ptr)});
}

namespace {

// The guest stack of a player thread: callbacks are small (allocators, file reads, event handlers), but a
// title's handler may call into other libraries; 256 KiB is the PS5 default pthread stack size class.
constexpr std::size_t GuestStackBytes = 256 * 1024;

struct GuestStack {
    void* mapping = nullptr;
    std::size_t bytes = 0;
    std::size_t guard = 0;

    GuestStack() {
        guard = std::max<std::size_t>(PS5_PAGE_SIZE, rt::platform::PageSize());
        bytes = GuestStackBytes + guard;
        constexpr int GuestReadWrite = 0x3;
        if (const int result = DoMapAnon(&mapping, bytes, GuestReadWrite, 0, PS5_PAGE_SIZE); result != 0) {
            char message[128];
            std::snprintf(message, sizeof(message), "libSceAvPlayer: cannot map a guest thread stack (0x%zx bytes): 0x%x", bytes, static_cast<unsigned>(result));
            throw std::runtime_error(message);
        }
        if (DoMprotect(mapping, guard, 0) != 0) {
            (void)DoMunmap(mapping, bytes);
            throw std::runtime_error("libSceAvPlayer: cannot protect a guest thread stack guard");
        }
    }
    ~GuestStack() {
        if (mapping != nullptr && DoMunmap(mapping, bytes) != 0) std::fprintf(stderr, "[avplayer] cannot release guest stack %p\n", mapping);
    }
    GuestStack(const GuestStack&) = delete;
    GuestStack& operator=(const GuestStack&) = delete;
    void* Usable() const { return static_cast<std::uint8_t*>(mapping) + guard; }
};

}  // namespace

GuestThread::GuestThread(const char* name, std::function<void()> body) {
    // The stack is mapped on the creating thread so a failure surfaces to the caller, not inside the thread.
    auto stack = std::make_shared<GuestStack>();
    thread = std::thread([name, stack, body = std::move(body)] {
        rt::guest::ThreadEnter(name, stack->Usable(), GuestStackBytes);
        struct Leave {
            const char* name;
            ~Leave() { rt::guest::ThreadLeave(name); }
        } leave{name};
        body();
    });
}

GuestThread::~GuestThread() {
    if (thread.joinable()) thread.join();
}

void GuestThread::Join() {
    if (thread.joinable()) thread.join();
}

}  // namespace AvPlayer
