// SPDX-License-Identifier: GPL-2.0-only
#include "MetalReadGuard.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/thread_status.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

namespace AgcDriver::Metal {
namespace {

// mach_exc.defs messages for EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES (MIG layout, 4-byte packing).
#pragma pack(push, 4)
struct ExceptionRequest {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t thread;
    mach_msg_port_descriptor_t task;
    NDR_record_t ndr;
    exception_type_t exception;
    mach_msg_type_number_t codeCount;
    std::int64_t code[2];
    char trailer[128];  // receive trailer room
};
struct ExceptionReply {
    mach_msg_header_t head;
    NDR_record_t ndr;
    kern_return_t result;
};
#pragma pack(pop)
constexpr mach_msg_id_t MachExceptionRaise = 2405;  // mach_exception_raise
constexpr int ServerThreads = 3;  // a fault of the device-lock holder is served while another resolver waits for that lock

int ProtOf(vm_prot_t p) {
    return ((p & VM_PROT_READ) ? PROT_READ : 0) | ((p & VM_PROT_WRITE) ? PROT_WRITE : 0) | ((p & VM_PROT_EXECUTE) ? PROT_EXEC : 0);
}

// Current protection of the page at `address`; false when it is not mapped.
bool QueryProtection(std::uintptr_t address, int* prot, std::uintptr_t* regionEnd) {
    mach_vm_address_t at = address;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&info), &count, &object) != KERN_SUCCESS) return false;
    if (at > address) {
        // `address` is in a gap; the next region starts at `at`.
        *prot = -1;
        *regionEnd = static_cast<std::uintptr_t>(at);
        return false;
    }
    *prot = ProtOf(info.protection);
    *regionEnd = static_cast<std::uintptr_t>(at + size);
    return true;
}

void* ServeTrampoline(void* self) {
    pthread_setname_np("aps5-rt-guard");
    static_cast<ReadGuard*>(self)->Serve();
    return nullptr;
}

}

ReadGuard& ReadGuard::Get() {
    static ReadGuard* guard = new ReadGuard();  // never destroyed: the exception threads outlive statics
    return *guard;
}

ReadGuard::ReadGuard() { page = static_cast<std::uintptr_t>(::getpagesize()); }

std::uint32_t ReadGuard::LockTimeoutMs() {
    static const std::uint32_t ms = [] {
        const char* v = std::getenv("APS5_RT_FAULT_TIMEOUT_MS");
        return v != nullptr ? static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10)) : 3000u;
    }();
    return ms;
}

bool ReadGuard::Start() {
    const std::lock_guard lock(startMutex);
    if (started) return Available();
    started = true;
    mach_port_t p = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p) != KERN_SUCCESS) return false;
    if (mach_port_insert_right(mach_task_self(), p, p, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) return false;
    // Only EXC_BAD_ACCESS. No task-level handler exists in a normal run (a debugger installs its own: run with
    // APS5_RT_EAGER_WRITEBACK=1 under lldb); faults this guard does not own fall through to the BSD signal path.
    if (task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, p, static_cast<exception_behavior_t>(EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES), THREAD_STATE_NONE) != KERN_SUCCESS) {
        std::fprintf(stderr, "[rt-resident] guard: task_set_exception_ports failed\n");
        return false;
    }
    port = p;
    for (int i = 0; i < ServerThreads; ++i) {
        pthread_t thread;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        const int rc = pthread_create(&thread, &attr, &ServeTrampoline, this);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            if (i == 0) {
                task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
                return false;
            }
            break;
        }
    }
    available.store(true, std::memory_order_release);
    return true;
}

void ReadGuard::SetResolver(Resolver r, void* context) {
    const std::lock_guard lock(mutex);
    resolver = r;
    resolverContext = context;
}

template <typename F> void ReadGuard::forEachOwnerOverlap(std::uintptr_t begin, std::uintptr_t end, F&& f) const {
    if (begin >= end || ownersByBegin.empty()) return;
    const auto from = begin > maxSpan ? begin - maxSpan : 0;
    for (auto it = ownersByBegin.lower_bound(from); it != ownersByBegin.end() && it->first < end; ++it) {
        const auto found = owners.find(it->second);
        if (found == owners.end() || found->second.end <= begin) continue;
        f(it->second, found->second);
    }
}

bool ReadGuard::Guard(std::uint64_t owner, std::uintptr_t begin, std::uintptr_t end) {
    if (!Available() || end <= begin) return false;
    begin &= ~(page - 1);
    end = (end + page - 1) & ~(page - 1);
    const std::lock_guard lock(mutex);
    if (const auto found = owners.find(owner); found != owners.end()) return found->second.begin == begin && found->second.end == end;
    for (const auto& [pb, pe] : pins)
        if (pb < end && begin < pe) {  // GX-HOSTWRITE-PIN: a host call is writing these pages
            stats.pinRefusals.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    Owner o;
    o.begin = begin;
    o.end = end;
    o.claimed.assign((end - begin) / page, false);
    std::vector<std::uintptr_t> close;  // pages to make PROT_NONE (new or peeked)
    std::uintptr_t regionEnd = 0;
    int regionProt = -1;
    bool regionMapped = false;
    for (auto p = begin; p < end; p += page) {
        if (auto it = pages.find(p); it != pages.end()) {
            ++it->second.owners;
            if (it->second.peeked) close.push_back(p);
            o.claimed[(p - begin) / page] = true;
            continue;
        }
        if (p >= regionEnd) {
            regionMapped = QueryProtection(p, &regionProt, &regionEnd);
            if (regionEnd <= p) regionEnd = p + page;  // query failed: one page at a time
        }
        if (!regionMapped || (regionProt & (PROT_READ | PROT_WRITE)) == 0) continue;  // nothing the CPU could touch
        pages.emplace(p, PageState{1, regionProt, false});
        close.push_back(p);
        o.claimed[(p - begin) / page] = true;
    }
    if (std::none_of(o.claimed.begin(), o.claimed.end(), [](bool b) { return b; })) return false;
    // Close in runs.
    bool failed = false;
    for (std::size_t i = 0; i < close.size();) {
        std::size_t j = i + 1;
        while (j < close.size() && close[j] == close[j - 1] + page) ++j;
        if (::mprotect(reinterpret_cast<void*>(close[i]), close[j - 1] + page - close[i], PROT_NONE) != 0) failed = true;
        i = j;
    }
    for (const auto p : close) pages.at(p).peeked = false;
    ownersByBegin.emplace(begin, owner);
    maxSpan = std::max(maxSpan, end - begin);
    auto& stored = owners.emplace(owner, std::move(o)).first->second;
    ownerCount.store(owners.size(), std::memory_order_release);
    if (failed) {
        stats.mprotectFailures.fetch_add(1, std::memory_order_relaxed);
        releaseLocked(owner, stored);
        return false;
    }
    return true;
}

void ReadGuard::restoreLocked(std::vector<std::pair<std::uintptr_t, int>>& restore) {
    std::sort(restore.begin(), restore.end());
    for (std::size_t i = 0; i < restore.size();) {
        std::size_t j = i + 1;
        while (j < restore.size() && restore[j].first == restore[j - 1].first + page && restore[j].second == restore[i].second) ++j;
        ::mprotect(reinterpret_cast<void*>(restore[i].first), restore[j - 1].first + page - restore[i].first, restore[i].second);
        i = j;
    }
}

void ReadGuard::releaseLocked(std::uint64_t owner, Owner& o) {
    std::vector<std::pair<std::uintptr_t, int>> restore;
    for (std::size_t i = 0; i < o.claimed.size(); ++i) {
        if (!o.claimed[i]) continue;
        const auto p = o.begin + i * page;
        auto it = pages.find(p);
        if (it == pages.end()) continue;
        if (--it->second.owners == 0) {
            restore.emplace_back(p, it->second.before);
            pages.erase(it);
        }
    }
    restoreLocked(restore);
    for (auto [b, e] = ownersByBegin.equal_range(o.begin); b != e; ++b)
        if (b->second == owner) {
            ownersByBegin.erase(b);
            break;
        }
    owners.erase(owner);
    ownerCount.store(owners.size(), std::memory_order_release);
}

void ReadGuard::Release(std::uint64_t owner) {
    const std::lock_guard lock(mutex);
    if (auto found = owners.find(owner); found != owners.end()) releaseLocked(owner, found->second);
}

void ReadGuard::Lift(std::uint64_t owner) {
    const std::lock_guard lock(mutex);
    if (auto found = owners.find(owner); found != owners.end()) {
        releaseLocked(owner, found->second);
        lifted.push_back(owner);
    }
}

std::vector<std::uint64_t> ReadGuard::TakeLifted() {
    const std::lock_guard lock(mutex);
    auto out = std::move(lifted);
    lifted.clear();
    return out;
}

bool ReadGuard::Holds(std::uint64_t owner) const {
    const std::lock_guard lock(mutex);
    return owners.count(owner) != 0;
}

void ReadGuard::breakLocked(std::uint64_t owner) {
    auto found = owners.find(owner);
    if (found == owners.end()) return;
    releaseLocked(owner, found->second);
    if (std::find(broken.begin(), broken.end(), owner) == broken.end()) broken.push_back(owner);
    stats.breaks.fetch_add(1, std::memory_order_relaxed);
}

std::vector<std::uint64_t> ReadGuard::TakeBroken() {
    const std::lock_guard lock(mutex);
    auto out = std::move(broken);
    broken.clear();
    return out;
}

bool ReadGuard::Broken(std::uint64_t owner) const {
    const std::lock_guard lock(mutex);
    return std::find(broken.begin(), broken.end(), owner) != broken.end();
}

void ReadGuard::Pin(std::uintptr_t begin, std::uintptr_t end) {
    if (end <= begin) return;
    begin &= ~(page - 1);
    end = (end + page - 1) & ~(page - 1);
    const std::lock_guard lock(mutex);
    pins.emplace_back(begin, end);
}

void ReadGuard::Unpin(std::uintptr_t begin, std::uintptr_t end) {
    if (end <= begin) return;
    begin &= ~(page - 1);
    end = (end + page - 1) & ~(page - 1);
    const std::lock_guard lock(mutex);
    for (auto it = pins.begin(); it != pins.end(); ++it)
        if (it->first == begin && it->second == end) {
            *it = pins.back();
            pins.pop_back();
            return;
        }
}

void ReadGuard::ClearPins() {
    const std::lock_guard lock(mutex);
    pins.clear();
}

std::size_t ReadGuard::Pins() const {
    const std::lock_guard lock(mutex);
    return pins.size();
}

bool ReadGuard::AnyGuarded(std::uintptr_t begin, std::uintptr_t end) const {
    if (ownerCount.load(std::memory_order_acquire) == 0 || end <= begin) return false;
    begin &= ~(page - 1);
    const std::lock_guard lock(mutex);
    bool any = false;
    forEachOwnerOverlap(begin, end, [&](std::uint64_t, const Owner& o) {
        if (any) return;
        const auto first = std::max(begin, o.begin), last = std::min(end, o.end);
        for (auto p = first; p < last && !any; p += page) any = o.claimed[(p - o.begin) / page];
    });
    return any;
}

bool ReadGuard::PageHeld(std::uintptr_t address) const {
    const std::lock_guard lock(mutex);
    return pages.count(address & ~(page - 1)) != 0;
}

std::vector<std::uint64_t> ReadGuard::OwnersOf(std::uintptr_t begin, std::uintptr_t end) const {
    std::vector<std::uint64_t> out;
    if (end <= begin) return out;
    begin &= ~(page - 1);
    const std::lock_guard lock(mutex);
    forEachOwnerOverlap(begin, end, [&](std::uint64_t owner, const Owner& o) {
        const auto first = std::max(begin, o.begin), last = std::min(end, o.end);
        for (auto p = first; p < last; p += page)
            if (o.claimed[(p - o.begin) / page]) {
                out.push_back(owner);
                return;
            }
    });
    std::sort(out.begin(), out.end());
    return out;
}

std::size_t ReadGuard::Pages() const {
    const std::lock_guard lock(mutex);
    return pages.size();
}

void ReadGuard::Invalidate(std::uintptr_t begin, std::uintptr_t end) {
    if (ownerCount.load(std::memory_order_acquire) == 0 || end <= begin) return;
    begin &= ~(page - 1);
    end = (end + page - 1) & ~(page - 1);
    const std::lock_guard lock(mutex);
    std::vector<std::uint64_t> hit;
    forEachOwnerOverlap(begin, end, [&](std::uint64_t owner, const Owner&) { hit.push_back(owner); });
    if (hit.empty()) return;
    // Pages the mutation re-protected or unmapped are no longer ours: forget them (never restored).
    bool changed = false;
    std::uintptr_t regionEnd = 0;
    int prot = -1;
    bool mapped = false;
    for (auto p = begin; p < end; p += page) {
        auto it = pages.find(p);
        if (it == pages.end()) continue;
        if (p >= regionEnd) {
            mapped = QueryProtection(p, &prot, &regionEnd);
            if (regionEnd <= p) regionEnd = p + page;
        }
        const int ours = it->second.peeked ? PROT_READ : PROT_NONE;
        if (mapped && prot == ours) continue;  // untouched by the mutation (still our protection)
        pages.erase(it);
        changed = true;
        stats.invalidated.fetch_add(1, std::memory_order_relaxed);
        for (const auto owner : hit) {
            auto& o = owners.at(owner);
            if (p >= o.begin && p < o.end) o.claimed[(p - o.begin) / page] = false;
        }
    }
    if (!changed) return;
    // Every owner that lost a page: its target's bytes may have changed without a fault (the mutation made them
    // accessible), so its pending results must never be retiled. The rest of its pages are released now.
    for (const auto owner : hit) {
        auto& o = owners.at(owner);
        const auto first = std::max(begin, o.begin), last = std::min(end, o.end);
        bool lost = false;
        for (auto p = first; p < last && !lost; p += page) lost = pages.count(p) == 0;
        if (lost) breakLocked(owner);
    }
}

bool ReadGuard::LogicalProtection(std::uintptr_t address, std::uintptr_t limit, bool* readable, bool* writable, std::uintptr_t* runEnd) const {
    if (ownerCount.load(std::memory_order_acquire) == 0) return false;
    const auto first = address & ~(page - 1);
    const std::lock_guard lock(mutex);
    const auto it = pages.find(first);
    if (it == pages.end()) return false;
    const int before = it->second.before;
    auto p = first + page;
    while (p < limit) {
        const auto next = pages.find(p);
        if (next == pages.end() || next->second.before != before) break;
        p += page;
    }
    *readable = (before & PROT_READ) != 0;
    *writable = *readable && (before & PROT_WRITE) != 0;
    *runEnd = std::min(p, limit);
    return true;
}

std::uintptr_t ReadGuard::CreateWrapAlias(std::uintptr_t begin, std::uintptr_t end, bool* failed, bool scanHost, WrapScan* scan) {
    *failed = false;
    WrapScan local;
    WrapScan& found = scan != nullptr ? *scan : local;
    found = WrapScan{};
    if (end <= begin || (!scanHost && ownerCount.load(std::memory_order_acquire) == 0)) return 0;
    const auto first = begin & ~(page - 1);  // (windows are page aligned: first == begin)
    const std::lock_guard lock(mutex);  // held pages and their protection stay as they are while the alias is made
    if (!pages.empty())
        for (auto p = first; p < end; p += page) found.heldPages += pages.count(p);
    // GX-RT-RESIDENT v3 (GX-RT-NATIVE): pages this guard does not hold whose host protection is not read-write.
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> other;  // page runs
    if (scanHost) {
        for (std::uintptr_t at = first; at < end;) {
            int prot = -1;
            std::uintptr_t regionEnd = 0;
            const bool mapped = QueryProtection(at, &prot, &regionEnd);
            if (regionEnd <= at) regionEnd = at + page;  // query failed: one page at a time
            const auto last = std::min(regionEnd, end);
            if (!mapped || (prot & (PROT_READ | PROT_WRITE)) != (PROT_READ | PROT_WRITE)) {
                for (auto p = at; p < last; p += page) {
                    if (pages.count(p) != 0) continue;  // held: its pre-guard protection below
                    if (found.otherPages++ == 0) {
                        found.firstOther = p;
                        found.otherProtection = mapped ? prot : -1;
                    }
                    if (!other.empty() && other.back().second == p) other.back().second = p + page;
                    else other.emplace_back(p, p + page);
                }
            }
            at = (last + page - 1) & ~(page - 1);
        }
    }
    if (found.heldPages == 0 && found.otherPages == 0) return 0;
    mach_vm_address_t alias = 0;
    vm_prot_t cur = VM_PROT_NONE, max = VM_PROT_NONE;
    if (mach_vm_remap(mach_task_self(), &alias, end - begin, 0, VM_FLAGS_ANYWHERE, mach_task_self(), static_cast<mach_vm_address_t>(begin), FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS) {
        stats.aliasFailures.fetch_add(1, std::memory_order_relaxed);
        *failed = true;
        return 0;
    }
    // The alias inherits each page's current protection: give the held pages theirs from before the guard, so the
    // wrap sees exactly what it would have seen without guards.
    bool ok = true;
    if (found.heldPages != 0)
        for (auto p = first; p < end && ok; p += page) {
            const auto it = pages.find(p);
            if (it == pages.end()) continue;
            vm_prot_t prot = VM_PROT_NONE;
            if (it->second.before & PROT_READ) prot |= VM_PROT_READ;
            if (it->second.before & PROT_WRITE) prot |= VM_PROT_WRITE;
            ok = mach_vm_protect(mach_task_self(), alias + (p - begin), page, FALSE, prot) == KERN_SUCCESS;
        }
    // The other non-read-write pages: read-write on the alias only (the guest's addresses keep their protection), or
    // read-only when the entry's maximum protection forbids writes (the GPU could not store there anyway).
    for (std::size_t i = 0; i < other.size() && ok; ++i) {
        const auto at = alias + (other[i].first - begin);
        const auto bytes = other[i].second - other[i].first;
        ok = mach_vm_protect(mach_task_self(), at, bytes, FALSE, VM_PROT_READ | VM_PROT_WRITE) == KERN_SUCCESS ||
             mach_vm_protect(mach_task_self(), at, bytes, FALSE, VM_PROT_READ) == KERN_SUCCESS;
    }
    if (!ok) {
        mach_vm_deallocate(mach_task_self(), alias, end - begin);
        stats.aliasFailures.fetch_add(1, std::memory_order_relaxed);
        *failed = true;
        return 0;
    }
    stats.aliases.fetch_add(1, std::memory_order_relaxed);
    if (found.otherPages != 0) stats.hostAliases.fetch_add(1, std::memory_order_relaxed);
    return static_cast<std::uintptr_t>(alias);
}

void ReadGuard::ReleaseWrapAlias(std::uintptr_t alias, std::size_t bytes) {
    if (alias != 0 && bytes != 0) mach_vm_deallocate(mach_task_self(), static_cast<mach_vm_address_t>(alias), bytes);
}

bool ReadGuard::handle(const Fault& fault) {
    const auto p = fault.address & ~(page - 1);
    Resolver r = nullptr;
    void* context = nullptr;
    {
        const std::lock_guard lock(mutex);
        const auto it = pages.find(p);
        if (it == pages.end()) {
            // Released by another server thread meanwhile (the retry succeeds), or not ours at all.
            return false;
        }
        r = resolver;
        context = resolverContext;
    }
    stats.faults.fetch_add(1, std::memory_order_relaxed);
    if (fault.access == Access::Read) stats.reads.fetch_add(1, std::memory_order_relaxed);
    if (fault.access == Access::Write) stats.writes.fetch_add(1, std::memory_order_relaxed);
    if (r != nullptr) r(context, fault);
    const std::lock_guard lock(mutex);
    const auto it = pages.find(p);
    if (it == pages.end()) {
        stats.resolved.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // Fallback: the device could not resolve (its lock is held by the faulting thread, or past the timeout).
    const bool store = fault.access == Access::Write || (fault.access == Access::Unknown && it->second.peeked);
    if (!store) {
        if (!it->second.peeked) {
            ::mprotect(reinterpret_cast<void*>(p), page, PROT_READ);
            it->second.peeked = true;
            stats.peeks.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }
    // A store the write-back cannot precede: the owners' results are dropped, never retiled over it.
    std::vector<std::uint64_t> hit;
    forEachOwnerOverlap(p, p + page, [&](std::uint64_t owner, const Owner& o) {
        if (o.claimed[(p - o.begin) / page]) hit.push_back(owner);
    });
    for (const auto owner : hit) breakLocked(owner);
    return true;
}

void ReadGuard::Serve() {
    for (;;) {
        ExceptionRequest request{};
        request.head.msgh_size = sizeof(request);
        request.head.msgh_local_port = port;
        if (mach_msg(&request.head, MACH_RCV_MSG | MACH_RCV_LARGE, 0, sizeof(request), port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS) continue;
        kern_return_t result = KERN_FAILURE;
        if (request.head.msgh_id == MachExceptionRaise && request.exception == EXC_BAD_ACCESS && request.codeCount >= 2) {
            Fault fault;
            fault.address = static_cast<std::uintptr_t>(request.code[1]);
            fault.thread = static_cast<std::uint32_t>(request.thread.name);
#if defined(__aarch64__)
            arm_thread_state64_t state{};
            mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
            if (thread_get_state(request.thread.name, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state), &count) == KERN_SUCCESS) fault.pc = arm_thread_state64_get_pc(state);
            arm_exception_state64_t exc{};
            mach_msg_type_number_t excCount = ARM_EXCEPTION_STATE64_COUNT;
            if (thread_get_state(request.thread.name, ARM_EXCEPTION_STATE64, reinterpret_cast<thread_state_t>(&exc), &excCount) == KERN_SUCCESS) {
                const auto ec = (exc.__esr >> 26) & 0x3fu;
                if (ec == 0x24 || ec == 0x25) fault.access = (exc.__esr & (1u << 6)) != 0 ? Access::Write : Access::Read;  // data abort: ISS WnR
            }
#endif
            if (handle(fault)) {
                result = KERN_SUCCESS;
            } else {
                // Not ours (now). A page another server thread released meanwhile allows the access: retry it.
                // Anything else is a real fault for the BSD signal path.
                int prot = 0;
                std::uintptr_t end = 0;
                const bool mapped = QueryProtection(fault.address & ~(page - 1), &prot, &end);
                const int need = fault.access == Access::Write ? PROT_WRITE : PROT_READ;
                result = mapped && fault.access != Access::Unknown && (prot & need) != 0 ? KERN_SUCCESS : KERN_FAILURE;
            }
            if (result == KERN_FAILURE) stats.foreign.fetch_add(1, std::memory_order_relaxed);
        }
        if (request.thread.name != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), request.thread.name);
        if (request.task.name != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), request.task.name);
        ExceptionReply reply{};
        reply.head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(request.head.msgh_bits), 0);
        reply.head.msgh_remote_port = request.head.msgh_remote_port;
        reply.head.msgh_local_port = MACH_PORT_NULL;
        reply.head.msgh_id = request.head.msgh_id + 100;
        reply.head.msgh_size = sizeof(reply);
        reply.ndr = NDR_record;
        reply.result = result;
        mach_msg(&reply.head, MACH_SEND_MSG, sizeof(reply), 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    }
}

}
