// Internal state of libldr_rt (not installed).
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "guest_state.h"
#include "ldr/loader.h"

namespace ldr {

struct Module {
    bool imageRegistered = false;  // segments registered with the runtime's GuestAllocations registry
    int handle = 0;
    const ldr_module_desc* desc = nullptr;
    void* dl = nullptr;              // dlopen handle (nullptr for linked-in descriptors)
    uint64_t bias = 0;               // runtime VA = bias + link address
    uint64_t lo = 0, hi = 0;         // runtime range of the committed image (page aligned)
    bool reserved = false;           // the range is our own reservation (fixed-address image) vs. arena carve-out
    uint32_t tlsIndex = 0;           // 1-based DTV index, 0 = no PT_TLS
    int64_t tlsOffset = 0;           // static TLS: block at tp - tlsOffset; 0 = dynamic only
    bool started = false;
    int refs = 1;                    // dynlib load count
    int dependents = 0;              // loaded modules with at least one import bound into this one
    std::vector<Module*> boundTo;    // guest modules this one's imports bound to (each once)
    std::vector<uint64_t> importValue;   // per import: bound value (VA or data address), filled during relocation
    std::vector<uint8_t> importBound;
    std::vector<uint64_t> ownedSlots;    // slots allocated for this module's missing imports
};

struct Range {
    uint64_t lo, hi;
    const Module* mod;
};

struct HostExport {
    const ldr_host_export* e;
    uint64_t slot;  // guest VA in the slot window (functions; allocated on first bind, stable afterwards)
};

struct ThreadTls;

struct Globals {
    static constexpr uint64_t kSlotStride = 16;
    static constexpr uint64_t kMaxSlots = 1u << 20;      // 16 MiB of window for code slots
    static constexpr uint64_t kMaxDataSlots = 1u << 16;  // 4 MiB of no-access data slots

    ldr_config cfg{};
    bool initialised = false;
    std::recursive_mutex loadLock;   // loading, relocation, init/fini (guest initialisers may re-enter)
    std::shared_mutex tableLock;     // address table + export registry (lookups take it shared)
    // Bumped (under the unique tableLock) whenever a module is added or removed or code slots are retired:
    // invalidates every thread's recompHook resolve cache (APS5_NO_RESOLVE_CACHE=1 disables the cache).
    std::atomic<uint64_t> tableGen{1};
    // Host overrides of guest function entries (ldr_override_install): runtime VA -> host replacement. Consulted by
    // lookupLocked only after a module-table hit and only when non-empty, so with no override installed the cost is
    // one predictable branch on the (cached) resolve miss path. Sorted by va; written under the unique tableLock.
    struct Override { uint64_t va; ldr_guest_fn fn; ldr_guest_fn original; };
    std::vector<Override> overrides;

    uint64_t arenaCursor = 0, arenaEnd = 0;
    uint64_t windowBase = 0;
    uint64_t sentinel = 0;
    std::atomic<ldr_guest_fn> slots[kMaxSlots];
    uint64_t slotCount = 0;
    uint64_t dataSlotCount = 0;
    std::map<uint64_t, std::string> slotNames;

    std::multimap<std::string, HostExport> hostExports;   // by NID
    std::vector<std::unique_ptr<Module>> modules;         // load order
    std::vector<Range> ranges;                            // sorted by lo
    int nextHandle = 1;
    std::string moduleDir;
    ldr_bind_observer bindObserver = nullptr;
    void* bindObserverUser = nullptr;
    int missingPolicy = LDR_MISSING_THUNK;

    // TLS
    std::mutex tlsLock;
    bool staticFrozen = false;
    uint64_t staticSize = 0;        // bytes below the TCB used by static blocks (incl. surplus once frozen)
    uint64_t staticUsed = 0;        // highest offset assigned so far
    uint64_t staticAlign = 16;
    uint32_t nextTlsIndex = 1;
    uint64_t tlsGeneration = 1;
    std::vector<ThreadTls*> threads;
};

Globals& G();

int setError(int code, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void logv(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
uint64_t pageSize();
uint64_t alignUp(uint64_t v, uint64_t a);
uint64_t alignDown(uint64_t v, uint64_t a);

uint64_t allocSlot(ldr_guest_fn fn);
void unloadedSlot(void* ctx);  // bound to the slots of an unloaded module's missing imports
uint64_t allocDataSlot();
ldr_guest_fn lookupLocked(uint64_t va, uint64_t* biasOut = nullptr);
const Module* moduleForLocked(uint64_t va);
std::string describeVa(uint64_t va);
int initLocked(const ldr_config* cfg);
int registerExportsLocked(const ldr_host_export* t, size_t n);
uint64_t guestCallInts(uint64_t fn, int n, const uint64_t* a);
extern const ldr_runtime kRuntime;

// Tls.cpp
rt_guest_state* currentState();
int tlsReserveExecutable(const ldr_module_desc* d);  // index 1 + first static block for the executable
int tlsAssignModule(Module& m);          // index + static offset (if possible); called with loadLock held
void tlsReleaseModule(Module& m);
void tlsInitNewStaticBlock(const Module& m);  // copy the template into every live thread (late static module)

}  // namespace ldr
