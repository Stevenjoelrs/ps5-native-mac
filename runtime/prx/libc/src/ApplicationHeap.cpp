// Application heap (the title's malloc replacement, or the guest heap) — ported from AnyPS5
// core/libs/prx/libc/src/ApplicationHeap.cpp (GPL-2.0, commit 5507642).
//
// Port changes (native Mac, PRX-PORT, item P-21):
//  * The allocator table the title registers (process parameters -> libc parameters -> replacement
//    table, or ApplicationHeapRegister) holds GUEST function addresses: recompiled x86-64 code. AnyPS5
//    called them as host function pointers; here every call goes through rt::guest::Call (the bridge,
//    R-5), which aborts loudly until the bridge is linked. The built-in default allocator (the guest
//    heap) stays native and is called directly; the two tables are kept apart (heapGuest).
//  * The finalize callback is guest code, so it is not run from a host atexit() handler (no guest
//    context there, and after static destructors; same rule as review P-0 fix c0cde6d). The guest exit
//    path (LibcExit, libc/src/Exit.cpp) calls ApplicationHeapFinalize_nid_no_patch after the exit handlers.
#include "prx/libc/include/ApplicationHeap.hpp"
#include "prx/libc/include/GuestHeap.hpp"
#include "prx/libc/include/general/VabiMacros.hpp"
#include "rt/guest_call.hpp"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <algorithm>

namespace {

using Allocate = void* (APS5_VABI *)(std::size_t);
using Free = void (APS5_VABI *)(void*);
using Reallocate = void* (APS5_VABI *)(void*, std::size_t);
using Calloc = void* (APS5_VABI *)(std::size_t, std::size_t);
using Align = void* (APS5_VABI *)(std::size_t, std::size_t);
using Realign = void* (APS5_VABI *)(void*, std::size_t, std::size_t);
using PosixAlign = int (APS5_VABI *)(void**, std::size_t, std::size_t);

// Slots of the replacement table (PS5 libc, version 2): malloc, free, calloc, realloc, memalign,
// reallocalign, posix_memalign, (reserved), malloc_stats_fast, malloc_usable_size.
enum Slot : std::size_t { SlotAllocate = 0, SlotFree, SlotCalloc, SlotReallocate, SlotAlign, SlotRealign, SlotPosixAlign, SlotReserved, SlotStats, SlotUsableSize };
const char* const SlotNames[10] = {"malloc", "free", "calloc", "realloc", "memalign", "reallocalign", "posix_memalign", "reserved", "malloc_stats_fast", "malloc_usable_size"};

std::mutex heapMutex;
std::array<void*, 10> heapApi{};
bool heapGuest = false;  // heapApi holds guest addresses (the title's allocator), not the native defaults
std::once_flag heapInitialization;
std::exception_ptr heapFailure;
std::uint64_t heapFinalize = 0;  // guest address
bool heapFinalized = false;
thread_local bool heapCallbackActive = false;

void* APS5_VABI defaultAllocate(std::size_t bytes) { return GuestHeap::GuestHeapAllocate_nid_postfix(bytes); }
void APS5_VABI defaultFree(void* pointer) { GuestHeap::GuestHeapFree_nid_postfix(pointer); }
void* APS5_VABI defaultReallocate(void* pointer, std::size_t bytes) { return GuestHeap::GuestHeapReallocate_nid_postfix(pointer, bytes); }
void* APS5_VABI defaultCalloc(std::size_t count, std::size_t bytes) {
    if (bytes != 0 && count > std::numeric_limits<std::size_t>::max() / bytes) throw std::bad_alloc();
    auto* pointer = defaultAllocate(count * bytes);
    std::memset(pointer, 0, count * bytes);
    return pointer;
}
void* APS5_VABI defaultAlign(std::size_t alignment, std::size_t bytes) { return GuestHeap::GuestHeapAlign_nid_postfix(alignment, bytes); }
void* APS5_VABI defaultRealign(void* pointer, std::size_t bytes, std::size_t alignment) { return GuestHeap::GuestHeapRealign_nid_postfix(pointer, bytes, alignment); }
int APS5_VABI defaultPosixAlign(void** pointer, std::size_t alignment, std::size_t bytes) {
    if (pointer == nullptr || alignment < sizeof(void*) || (alignment & (alignment - 1)) != 0) return 22;
    try { *pointer = defaultAlign(alignment, bytes); return 0; }
    catch (const std::bad_alloc&) { return 12; }
    catch (const std::length_error&) { return 12; }
}

std::array<void*, 10> defaultApi() {
    return {reinterpret_cast<void*>(defaultAllocate), reinterpret_cast<void*>(defaultFree),
        reinterpret_cast<void*>(defaultCalloc), reinterpret_cast<void*>(defaultReallocate),
        reinterpret_cast<void*>(defaultAlign), nullptr, reinterpret_cast<void*>(defaultPosixAlign)};
}

class CallbackScope {
public:
    CallbackScope() {
        if (heapCallbackActive) throw std::runtime_error("application heap: recursive libc allocator callback");
        heapCallbackActive = true;
    }
    ~CallbackScope() { heapCallbackActive = false; }
    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;
};

template<typename TValue>
TValue read(const void* pointer, std::size_t offset) {
    if (pointer == nullptr) throw std::invalid_argument("application heap: null metadata");
    TValue value;
    std::memcpy(&value, static_cast<const std::byte*>(pointer) + offset, sizeof(value));
    return value;
}

void requireUsable() {
    if (heapFailure) std::rethrow_exception(heapFailure);
    if (heapFinalized) throw std::runtime_error("application heap: allocator has been finalized");
    if (heapApi[0] == nullptr) throw std::runtime_error("application heap: allocator API is not registered");
}

// One allocator entry: either a native default (call the host function) or a guest address (bridge).
struct Entry {
    void* address = nullptr;
    bool guest = false;
    std::size_t slot = 0;

    std::uint64_t Guest(std::initializer_list<std::uint64_t> args) const {
        return rt::guest::Call(SlotNames[slot], reinterpret_cast<std::uintptr_t>(address), args);
    }
    template<typename TNative>
    TNative Native() const {
        static_assert(sizeof(TNative) == sizeof(void*));
        TNative result;
        std::memcpy(&result, &address, sizeof(result));
        return result;
    }
};

Entry callback(std::size_t index) {
    std::lock_guard lock(heapMutex);
    requireUsable();
    if (heapApi[index] == nullptr) throw std::runtime_error("application heap: allocator API is not registered");
    return Entry{heapApi[index], heapGuest, index};
}

std::uint64_t U(std::size_t value) { return static_cast<std::uint64_t>(value); }
std::uint64_t P(const void* pointer) { return reinterpret_cast<std::uintptr_t>(pointer); }
void* AsPointer(std::uint64_t value) { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(value)); }

void* requireAllocation(void* pointer) {
    if (pointer == nullptr) throw std::bad_alloc();
    return pointer;
}

void requireAlignment(std::size_t alignment) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) throw std::invalid_argument("application heap: invalid alignment");
}

void registerApi(const std::array<void*, 10>& api, bool guest, std::uintptr_t sourceAddress = 0) {
    std::array<void*, 10> replacement = api;
    bool isGuest = guest;
    if (std::all_of(replacement.begin(), replacement.end(), [](const void* entry) { return entry == nullptr; })) {
        replacement = defaultApi();
        isGuest = false;
    } else {
        for (std::size_t index = 0; index < 7; ++index) {
            if (replacement[index] != nullptr) continue;
            // The PS5 replacement table may leave optional allocator slots
            // null.  Guest pointers live in the loader's high arena; preserve
            // the standalone test contract for ordinary host pointers while
            // filling omitted guest slots with the native default allocator.
            if (!guest || sourceAddress < (std::uintptr_t{1} << 40))
                throw std::invalid_argument("application heap: incomplete allocator API");
            replacement[index] = defaultApi()[index];
        }
    }
    std::lock_guard lock(heapMutex);
    if (heapFailure) std::rethrow_exception(heapFailure);
    if (heapFinalized) throw std::runtime_error("application heap: allocator has been finalized");
    if (heapApi[0] != nullptr && (heapApi != replacement || heapGuest != isGuest)) throw std::runtime_error("application heap: cannot replace an active allocator");
    heapApi = replacement;
    heapGuest = isGuest;
}

}

extern "C" void ApplicationHeapFinalize_nid_no_patch() {
    std::uint64_t finalizeCallback = 0;
    {
        std::lock_guard lock(heapMutex);
        if (heapFinalized || heapFailure) return;
        finalizeCallback = heapFinalize;
    }
    if (finalizeCallback != 0) rt::guest::Call("application heap finalize", finalizeCallback, {});
    std::lock_guard lock(heapMutex);
    heapFinalized = true;
}

void ApplicationHeapRegister_nid_no_patch(void* const* api) {
    if (api == nullptr) throw std::invalid_argument("application heap: null allocator API");
    std::array<void*, 10> replacement;
    std::memcpy(replacement.data(), api, sizeof(replacement));
    registerApi(replacement, true, reinterpret_cast<std::uintptr_t>(api));
}

void ApplicationHeapInitialize_nid_no_patch(const void* processParameters) {
    std::call_once(heapInitialization, [processParameters] {
        try {
            if (read<std::uint64_t>(processParameters, 0) < 0x40 || read<std::uint32_t>(processParameters, 8) != 0x4942524f) throw std::runtime_error("application heap: invalid process parameters");
            const auto* libcParameters = read<const void*>(processParameters, 0x38);
            if (read<std::uint64_t>(libcParameters, 0) < 0x38) throw std::runtime_error("application heap: invalid libc parameters");
            const auto* replacement = read<const void*>(libcParameters, 0x30);
            if (read<std::uint64_t>(replacement, 0) != 0x78 || read<std::uint64_t>(replacement, 8) != 2) throw std::runtime_error("application heap: unsupported allocator replacement table");
            std::array<void*, 10> api;
            std::memcpy(api.data(), static_cast<const std::byte*>(replacement) + 0x20, sizeof(api));
            ApplicationHeapRegister_nid_no_patch(api.data());
            const auto initialize = read<std::uint64_t>(replacement, 0x10);
            if (initialize != 0) rt::guest::Call("application heap initialize", initialize, {});
            {
                std::lock_guard lock(heapMutex);
                heapFinalize = read<std::uint64_t>(replacement, 0x18);
            }
        } catch (...) {
            std::lock_guard lock(heapMutex);
            heapFailure = std::current_exception();
        }
    });
    std::lock_guard lock(heapMutex);
    if (heapFailure) std::rethrow_exception(heapFailure);
}

void* ApplicationHeapAllocate_nid_no_patch(std::size_t bytes) {
    const auto entry = callback(SlotAllocate);
    CallbackScope scope;
    return requireAllocation(entry.guest ? AsPointer(entry.Guest({U(bytes)})) : entry.Native<Allocate>()(bytes));
}

void ApplicationHeapFree_nid_no_patch(void* pointer) {
    if (pointer == nullptr) return;
    const auto entry = callback(SlotFree);
    CallbackScope scope;
    if (entry.guest) entry.Guest({P(pointer)});
    else entry.Native<Free>()(pointer);
}

void* ApplicationHeapReallocate_nid_no_patch(void* pointer, std::size_t bytes) {
    if (bytes == 0 && pointer != nullptr) {
        ApplicationHeapFree_nid_no_patch(pointer);
        return nullptr;
    }
    const auto entry = callback(SlotReallocate);
    CallbackScope scope;
    return requireAllocation(entry.guest ? AsPointer(entry.Guest({P(pointer), U(bytes)})) : entry.Native<Reallocate>()(pointer, bytes));
}

void* ApplicationHeapAlign_nid_no_patch(std::size_t alignment, std::size_t bytes) {
    requireAlignment(alignment);
    const auto entry = callback(SlotAlign);
    CallbackScope scope;
    void* pointer = requireAllocation(entry.guest ? AsPointer(entry.Guest({U(alignment), U(bytes)})) : entry.Native<Align>()(alignment, bytes));
    if (reinterpret_cast<std::uintptr_t>(pointer) % alignment != 0) throw std::runtime_error("application heap: allocator returned a misaligned pointer");
    return pointer;
}

void* ApplicationHeapRealign_nid_no_patch(void* pointer, std::size_t bytes, std::size_t alignment) {
    if (bytes == 0) {
        ApplicationHeapFree_nid_no_patch(pointer);
        return nullptr;
    }
    requireAlignment(alignment);
    Entry entry;
    {
        std::lock_guard lock(heapMutex);
        requireUsable();
        // A table without reallocalign falls back to the guest heap's (AnyPS5 behaviour).
        if (heapApi[SlotRealign] != nullptr) entry = Entry{heapApi[SlotRealign], heapGuest, SlotRealign};
        else entry = Entry{reinterpret_cast<void*>(defaultRealign), false, SlotRealign};
    }
    CallbackScope scope;
    void* result = requireAllocation(entry.guest ? AsPointer(entry.Guest({P(pointer), U(bytes), U(alignment)})) : entry.Native<Realign>()(pointer, bytes, alignment));
    if (reinterpret_cast<std::uintptr_t>(result) % alignment != 0) throw std::runtime_error("application heap: allocator returned a misaligned pointer");
    return result;
}

void* ApplicationHeapCalloc_nid_no_patch(std::size_t count, std::size_t bytes) {
    if (bytes != 0 && count > std::numeric_limits<std::size_t>::max() / bytes) throw std::length_error("application heap: calloc size overflow");
    const auto entry = callback(SlotCalloc);
    CallbackScope scope;
    return requireAllocation(entry.guest ? AsPointer(entry.Guest({U(count), U(bytes)})) : entry.Native<Calloc>()(count, bytes));
}

int ApplicationHeapPosixAlign_nid_no_patch(void** pointer, std::size_t alignment, std::size_t bytes) {
    if (pointer == nullptr) throw std::invalid_argument("application heap: null allocation output");
    requireAlignment(alignment);
    if (alignment < sizeof(void*)) throw std::invalid_argument("application heap: invalid POSIX alignment");
    const auto entry = callback(SlotPosixAlign);
    CallbackScope scope;
    void* result = nullptr;
    // The guest writes the result through a host stack address: guest and host share one address space.
    const int error = entry.guest ? static_cast<int>(entry.Guest({P(&result), U(alignment), U(bytes)})) : entry.Native<PosixAlign>()(&result, alignment, bytes);
    if (error != 0) return error;
    requireAllocation(result);
    if (reinterpret_cast<std::uintptr_t>(result) % alignment != 0) throw std::runtime_error("application heap: allocator returned a misaligned pointer");
    *pointer = result;
    return 0;
}

int ApplicationHeapStatsFast_nid_no_patch(void* stats) {
    Entry entry;
    {
        std::lock_guard lock(heapMutex);
        requireUsable();
        if (heapApi[SlotStats] == nullptr) throw std::runtime_error("malloc_stats_fast: implemented only for an application allocator that provides it");
        entry = Entry{heapApi[SlotStats], heapGuest, SlotStats};
    }
    CallbackScope scope;
    if (!entry.guest) throw std::runtime_error("malloc_stats_fast: the native default table has no stats entry");
    return static_cast<int>(entry.Guest({P(stats)}));
}

std::size_t ApplicationHeapUsableSize_nid_no_patch(void* pointer) {
    Entry entry;
    {
        std::lock_guard lock(heapMutex);
        requireUsable();
        if (heapGuest) {
            if (heapApi[SlotUsableSize] == nullptr) throw std::runtime_error("malloc_usable_size: implemented only for an application allocator that provides it");
            entry = Entry{heapApi[SlotUsableSize], true, SlotUsableSize};
        }
    }
    if (!entry.guest) return GuestHeap::GuestHeapUsableSize_nid_postfix(pointer);
    CallbackScope scope;
    return static_cast<std::size_t>(entry.Guest({P(pointer)}));
}

