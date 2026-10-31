// SPDX-License-Identifier: GPL-2.0-only
#include "OcclusionQueries.hpp"
#include "Common.hpp"
#include <algorithm>
#include <cstring>
#include <limits>

namespace AgcDriver::Metal {

namespace {
std::uint64_t slot(std::span<const std::byte> image, std::uint64_t offset) {
    std::uint64_t v = 0;
    std::memcpy(&v, image.data() + offset, sizeof v);
    return v;
}
void store(std::span<std::byte> image, std::uint64_t offset, std::uint64_t value) { std::memcpy(image.data() + offset, &value, sizeof value); }
}  // namespace

std::uint64_t OcclusionResult(std::span<const std::byte> image) {
    Require(image.size() >= OcclusionImageBytes, "OcclusionResult: image shorter than a query block");
    std::uint64_t begin = 0, end = 0;
    for (std::uint64_t b = 0; b < OcclusionBlocks; ++b) {
        begin += slot(image, b * OcclusionStride);
        end += slot(image, b * OcclusionStride + 8);
    }
    return end - begin;  // modulo 2^64: the ready bits of matching slots cancel
}

void WriteOcclusionImage(std::span<std::byte> image, std::uint64_t samples) {
    Require(image.size() >= OcclusionImageBytes, "WriteOcclusionImage: image shorter than a query block");
    for (std::uint64_t b = 0; b < OcclusionBlocks; ++b) {
        store(image, b * OcclusionStride, OcclusionReady);
        store(image, b * OcclusionStride + 8, OcclusionReady);
    }
    store(image, OcclusionCounterSlot, OcclusionReady | samples);
}

OcclusionQueries::OcclusionQueries(std::uint32_t counters) : busyUntil(std::clamp<std::uint32_t>(counters, 1, OcclusionMaxCounters), 0) {}

void OcclusionQueries::count(OcclusionFallback fallback) {
    ++totals.fallbacks[static_cast<std::size_t>(fallback)];
    ++window.fallbacks[static_cast<std::size_t>(fallback)];
}

bool OcclusionQueries::Begin(std::uint64_t base, std::uint64_t completedSerial, std::uint64_t openSerial, std::span<std::byte> contents) {
    Require(contents.size() >= BufferBytes(), "OcclusionQueries::Begin: visibility buffer shorter than the image ring");
    Harvest(completedSerial, contents);
    ++totals.begun;
    ++window.begun;
    if (active) {
        // Queries do not nest in UE's RHI; a begin over an open bracket abandons it (its end, if any, is answered
        // "visible" as NoBegin). Its image may hold counts recorded in the open batch: busy until that batch completed.
        if (active->image) busyUntil[*active->image] = openSerial;
        ++totals.superseded;
        ++window.superseded;
        active.reset();
    }
    Active next{base, std::nullopt, false, 0};
    const auto n = static_cast<std::uint32_t>(busyUntil.size());
    if (busyUntil[cursor] <= completedSerial) {
        next.image = cursor;
        cursor = (cursor + 1) % n;
        busyUntil[*next.image] = std::numeric_limits<std::uint64_t>::max();  // counting: busy until its end
        store(contents, static_cast<std::uint64_t>(*next.image) * OcclusionCounterBytes, OcclusionReady);  // Accumulate adds to it
    }
    active = next;
    return next.image.has_value();
}

OcclusionQueries::Ended OcclusionQueries::End(std::uint64_t base, std::uint64_t releaseSerial) {
    ++totals.ended;
    ++window.ended;
    Ended out;
    if (!active || active->base != base) {
        out.fallback = OcclusionFallback::NoBegin;
        count(out.fallback);
        return out;
    }
    const auto closed = *active;
    active.reset();
    if (!closed.image) {
        out.fallback = OcclusionFallback::RingFull;
        count(out.fallback);
        return out;
    }
    busyUntil[*closed.image] = releaseSerial;
    out.counterOffset = static_cast<std::uint64_t>(*closed.image) * OcclusionCounterBytes;
    out.draws = closed.draws;
    if (closed.tainted || closed.draws == 0) {
        out.fallback = closed.tainted ? OcclusionFallback::Tainted : OcclusionFallback::Empty;
        count(out.fallback);
        return out;
    }
    out.counterOffset = static_cast<std::uint64_t>(*closed.image) * OcclusionCounterBytes;
    pending.push_back({releaseSerial, *closed.image});
    return out;
}

void OcclusionQueries::Unpublished(std::uint64_t counterOffset) {
    const auto image = static_cast<std::uint32_t>(counterOffset / OcclusionCounterBytes);
    if (!pending.empty() && pending.back().image == image) pending.pop_back();
    count(OcclusionFallback::Unpublished);
}

void OcclusionQueries::Taint() {
    if (active) active->tainted = true;
}

void OcclusionQueries::NoteCountedDraw() {
    if (!Counting()) return;
    ++active->draws;
    ++totals.countedDraws;
    ++window.countedDraws;
}

std::optional<std::uint64_t> OcclusionQueries::CountingOffset() const {
    if (!Counting()) return std::nullopt;
    return static_cast<std::uint64_t>(*active->image) * OcclusionCounterBytes;
}

void OcclusionQueries::Harvest(std::uint64_t completedSerial, std::span<const std::byte> contents, std::vector<std::pair<std::uint64_t, std::uint64_t>>* results) {
    while (!pending.empty() && pending.front().serial <= completedSerial) {
        const auto image = pending.front().image;
        pending.pop_front();
        const auto offset = static_cast<std::uint64_t>(image) * OcclusionCounterBytes;
        if (contents.size() < offset + OcclusionCounterBytes) continue;
        const auto samples = slot(contents, offset) - OcclusionReady;  // the preset ready bit plus what the passes added
        if (results != nullptr) results->emplace_back(offset, samples);
        const bool converted = samples == OcclusionZeroAsVisibleSamples;
        for (auto* s : {&totals, &window}) {
            ++s->measured;
            if (converted) ++s->zeroAsVisible;
            else s->samples += samples;
            if (samples == 0 || converted) ++s->zero;
        }
    }
}

OcclusionQueries::Stats OcclusionQueries::TakeWindow() {
    const auto w = window;
    window = Stats{};
    return w;
}

}
