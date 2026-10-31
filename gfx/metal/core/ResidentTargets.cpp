// SPDX-License-Identifier: GPL-2.0-only
#include "ResidentTargets.hpp"
#include "Common.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tuple>

namespace AgcDriver::Metal {

namespace {
bool Set(const char* value) { return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0; }
}

RtMode RtModeFrom(const char* eagerWriteback, const char* verifyResident) {
    if (Set(eagerWriteback)) return RtMode::Eager;
    if (Set(verifyResident)) return RtMode::Verify;
    return RtMode::Resident;
}

RtMode RtModeFromEnvironment() { return RtModeFrom(std::getenv("APS5_RT_EAGER_WRITEBACK"), std::getenv("APS5_VERIFY_RT_RESIDENT")); }

const char* RtModeName(RtMode mode) {
    switch (mode) {
        case RtMode::Eager: return "eager";
        case RtMode::Resident: return "resident";
        case RtMode::Verify: return "verify";
    }
    return "?";
}

const char* RtFlushName(RtFlush cause) {
    static constexpr const char* names[] = {"gpu-read", "gpu-write", "broad-write", "alias", "cpu", "fault", "host-write", "scanout", "evict", "idle", "unguardable"};
    static_assert(sizeof(names) / sizeof(names[0]) == static_cast<std::size_t>(RtFlush::Count));
    return names[static_cast<std::size_t>(cause)];
}

const char* RtDiscardName(RtDiscard cause) {
    static constexpr const char* names[] = {"overwrite", "remap", "guard-broken", "no-path"};
    static_assert(sizeof(names) / sizeof(names[0]) == static_cast<std::size_t>(RtDiscard::Count));
    return names[static_cast<std::size_t>(cause)];
}

UseKind ClassifyGuestUse(bool texture, bool host, std::uint64_t begin, std::uint64_t end, bool write, std::uint64_t windowBegin, std::uint64_t windowEnd) {
    if (texture || host || begin >= end) return UseKind::Ignore;
    if (begin == 0 && end == UINT64_MAX) return UseKind::Ignore;  // ordering-only (label blits): no bytes named
    const bool broad = windowEnd > windowBegin && begin <= windowBegin && end >= windowEnd;
    if (broad) return write ? UseKind::BroadWrite : UseKind::BroadRead;
    return write ? UseKind::Write : UseKind::Read;
}

template <typename F> void ResidentTargets::forEachOverlap(std::uint64_t begin, std::uint64_t end, F&& f) const {
    if (begin >= end || byBegin.empty()) return;
    const auto from = begin > maxSpan ? begin - maxSpan : 0;
    for (auto it = byBegin.lower_bound(from); it != byBegin.end() && it->first < end; ++it) {
        const auto found = targets.find(it->second);
        if (found == targets.end() || found->second.end <= begin) continue;
        f(it->second, found->second);
    }
}

void ResidentTargets::index(std::uint64_t handle, const Target& t) {
    byBegin.emplace(t.begin, handle);
    maxSpan = std::max(maxSpan, t.end - t.begin);
}

void ResidentTargets::unindex(std::uint64_t handle, const Target& t) {
    for (auto [b, e] = byBegin.equal_range(t.begin); b != e; ++b)
        if (b->second == handle) {
            byBegin.erase(b);
            break;
        }
}

void ResidentTargets::NoteRendered(std::uint64_t handle, std::uint64_t begin, std::uint64_t end, std::uint64_t openSerial) {
    Require(begin < end, "resident target with an empty guest range");
    auto found = targets.find(handle);
    if (found == targets.end()) {
        Target t;
        t.begin = begin;
        t.end = end;
        t.dirtySerial = openSerial;
        index(handle, t);
        targets.emplace(handle, t);
        return;
    }
    auto& t = found->second;
    Require(!t.orphan, "a dropped render target rendered again (its handle was reused)");
    Require(t.begin == begin && t.end == end, "a resident target's guest range changed under the same handle");
    t.state = State::Dirty;
    t.dirtySerial = openSerial;
    t.releaseSerial = 0;
}

std::vector<std::uint64_t> ResidentTargets::Park(std::uint64_t serial, std::size_t* parked) {
    std::vector<std::uint64_t> unguarded;
    std::size_t n = 0;
    for (auto& [handle, t] : targets) {
        if (t.state != State::Dirty) continue;
        Require(t.dirtySerial <= serial, "a target rendered by a batch newer than the one submitted");
        t.state = State::Parked;
        ++n;
        if (!t.guarded) unguarded.push_back(handle);
    }
    std::sort(unguarded.begin(), unguarded.end(), [this](std::uint64_t a, std::uint64_t b) { return targets.at(a).begin < targets.at(b).begin; });
    if (parked != nullptr) *parked = n;
    return unguarded;
}

void ResidentTargets::NoteGuarded(std::uint64_t handle, bool guarded) {
    if (auto found = targets.find(handle); found != targets.end()) found->second.guarded = guarded;
}

void ResidentTargets::NoteClean(std::uint64_t handle, std::uint64_t serial, bool cpuTouched) {
    auto found = targets.find(handle);
    if (found == targets.end()) return;
    auto& t = found->second;
    t.state = State::Releasing;
    t.releaseSerial = std::max(t.releaseSerial, serial);
    t.cpuTouched = t.cpuTouched || cpuTouched;
}

std::vector<ResidentTargets::Released> ResidentTargets::Release(std::uint64_t completedSerial) {
    std::vector<Released> out;
    for (auto it = targets.begin(); it != targets.end();) {
        const auto& t = it->second;
        if (t.state != State::Releasing || t.releaseSerial > completedSerial) {
            ++it;
            continue;
        }
        out.push_back({it->first, t.begin, t.end, t.guarded, t.cpuTouched});
        unindex(it->first, t);
        it = targets.erase(it);
    }
    std::sort(out.begin(), out.end(), [](const Released& a, const Released& b) { return a.begin < b.begin; });
    return out;
}

void ResidentTargets::Forget(std::uint64_t handle) {
    auto found = targets.find(handle);
    if (found == targets.end()) return;
    auto& t = found->second;
    Require(t.state == State::Releasing, "dropping a render target whose GPU results are not written back (resident target still Dirty or Parked)");
    if (t.guarded) {
        t.orphan = true;  // the guard stays until the write-back's batch completed (Release)
        return;
    }
    unindex(handle, t);
    targets.erase(found);
}

void ResidentTargets::Untrack(std::uint64_t handle) {
    auto found = targets.find(handle);
    if (found == targets.end()) return;
    unindex(handle, found->second);
    targets.erase(found);
}

std::vector<std::uint64_t> ResidentTargets::Parked(std::uint64_t begin, std::uint64_t end) const {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> hits;
    forEachOverlap(begin, end, [&](std::uint64_t handle, const Target& t) {
        if (t.state == State::Parked) hits.emplace_back(t.begin, handle);
    });
    std::sort(hits.begin(), hits.end());
    std::vector<std::uint64_t> out;
    out.reserve(hits.size());
    for (const auto& [b, h] : hits) out.push_back(h);
    return out;
}

std::vector<std::uint64_t> ResidentTargets::Guarded(std::uint64_t begin, std::uint64_t end) const {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> hits;
    forEachOverlap(begin, end, [&](std::uint64_t handle, const Target& t) {
        if (t.guarded || t.state == State::Parked) hits.emplace_back(t.begin, handle);
    });
    std::sort(hits.begin(), hits.end());
    std::vector<std::uint64_t> out;
    out.reserve(hits.size());
    for (const auto& [b, h] : hits) out.push_back(h);
    return out;
}

const ResidentTargets::Target* ResidentTargets::Find(std::uint64_t handle) const {
    const auto found = targets.find(handle);
    return found != targets.end() ? &found->second : nullptr;
}

std::size_t ResidentTargets::Count(State state) const {
    std::size_t n = 0;
    for (const auto& [h, t] : targets) n += t.state == state;
    return n;
}

std::uint64_t ResidentTargets::Bytes(State state) const {
    std::uint64_t n = 0;
    for (const auto& [h, t] : targets)
        if (t.state == state) n += t.end - t.begin;
    return n;
}

std::vector<std::uint64_t> ResidentTargets::Handles() const {
    std::vector<std::uint64_t> out;
    out.reserve(targets.size());
    for (const auto& [h, t] : targets) out.push_back(h);
    std::sort(out.begin(), out.end());
    return out;
}

UseWriteBacks PlanUseWriteBacks(const ResidentTargets& targets, std::span<const GuestUseView> uses, bool broadReadsFlush) {
    UseWriteBacks plan;
    std::vector<std::tuple<std::uint64_t, std::uint64_t, RtFlush>> hits;  // (begin, handle, cause)
    const auto add = [&](std::uint64_t handle, RtFlush cause) {
        for (auto& [b, h, c] : hits)
            if (h == handle) {
                // A store outranks a read for the counters (the first store decides the reason).
                if (c == RtFlush::GpuRead && cause != RtFlush::GpuRead) c = cause;
                return;
            }
        hits.emplace_back(targets.Find(handle)->begin, handle, cause);
    };
    for (const auto& u : uses) {
        switch (u.kind) {
            case UseKind::Ignore: break;
            case UseKind::Read:
                for (const auto h : targets.Parked(u.begin, u.end)) add(h, RtFlush::GpuRead);
                break;
            case UseKind::Write:
                for (const auto h : targets.Parked(u.begin, u.end)) add(h, RtFlush::GpuWrite);
                break;
            case UseKind::BroadWrite:
                for (const auto h : targets.Parked(u.begin, u.end)) add(h, RtFlush::BroadWrite);
                break;
            case UseKind::BroadRead: {
                const auto parked = targets.Parked(u.begin, u.end);
                if (broadReadsFlush) {
                    for (const auto h : parked) add(h, RtFlush::GpuRead);
                } else if (!parked.empty()) {
                    ++plan.broadReadsSkipped;
                }
                break;
            }
        }
    }
    std::sort(hits.begin(), hits.end());
    plan.handles.reserve(hits.size());
    for (const auto& [b, h, c] : hits) plan.handles.emplace_back(h, c);
    return plan;
}

StorePlan PlanGpuStore(const ResidentTargets& targets, std::uint64_t begin, std::uint64_t end) {
    StorePlan plan;
    for (const auto h : targets.Parked(begin, end)) {
        const auto* t = targets.Find(h);
        if (t->begin >= begin && t->end <= end) plan.discard.push_back(h);
        else plan.writeBack.push_back(h);
    }
    return plan;
}

std::uint64_t RtCounters::FlushedTotal() const {
    std::uint64_t n = 0;
    for (const auto v : flushed) n += v;
    return n;
}

std::uint64_t RtCounters::DiscardedTotal() const {
    std::uint64_t n = 0;
    for (const auto v : discarded) n += v;
    return n;
}

std::string FormatRtCounters(RtMode mode, const RtCounters& c, std::size_t parked, std::uint64_t parkedBytes, std::size_t guardedTargets, std::uint64_t guardedPages) {
    char head[512];
    std::snprintf(head, sizeof head, "[rt-resident] mode=%s deferred %llu flushed %llu discarded %llu faults %llu (read %llu write %llu resolved %llu fallback %llu) | parked %zu (%llu MiB) guarded %zu targets %llu pages, parks %llu guards %llu releases %llu unguardable %llu broad-reads-skipped %llu",
                  RtModeName(mode), static_cast<unsigned long long>(c.deferred), static_cast<unsigned long long>(c.FlushedTotal()), static_cast<unsigned long long>(c.DiscardedTotal()),
                  static_cast<unsigned long long>(c.faults), static_cast<unsigned long long>(c.faultReads), static_cast<unsigned long long>(c.faultWrites),
                  static_cast<unsigned long long>(c.faultsResolved), static_cast<unsigned long long>(c.faultFallbacks), parked, static_cast<unsigned long long>(parkedBytes >> 20), guardedTargets,
                  static_cast<unsigned long long>(guardedPages), static_cast<unsigned long long>(c.parks), static_cast<unsigned long long>(c.guards), static_cast<unsigned long long>(c.releases),
                  static_cast<unsigned long long>(c.unguardable), static_cast<unsigned long long>(c.broadReadsSkipped));
    std::string line = head;
    line += " | flushed:";
    for (std::size_t i = 0; i < c.flushed.size(); ++i)
        if (c.flushed[i] != 0) line += " " + std::string(RtFlushName(static_cast<RtFlush>(i))) + "=" + std::to_string(c.flushed[i]);
    line += " | discarded:";
    for (std::size_t i = 0; i < c.discarded.size(); ++i)
        if (c.discarded[i] != 0) line += " " + std::string(RtDiscardName(static_cast<RtDiscard>(i))) + "=" + std::to_string(c.discarded[i]);
    if (mode == RtMode::Verify) line += " | violations " + std::to_string(c.violations);
    return line;
}

}
