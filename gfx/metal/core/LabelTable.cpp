// SPDX-License-Identifier: GPL-2.0-only
#include "LabelTable.hpp"
#include <algorithm>
#include <cstring>
#include <limits>

namespace AgcDriver::Metal {

std::vector<std::pair<std::uint64_t, std::uint64_t>> LabelTable::GroupDwords(std::uint64_t address, std::size_t bytes, std::uint64_t stamp) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    if (bytes > LabelTableBytes || address % 4 != 0) return out;
    for (std::size_t offset = 0; offset + 4 <= bytes; offset += 4) out.emplace_back(address + offset, stamp);
    return out;
}

void LabelTable::note(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue, std::uint64_t batch, bool behindCompletion) {
    std::lock_guard lock(mutex);
    if (bytes.size() > LabelTableBytes) {
        labels.erase(labels.lower_bound(address), labels.lower_bound(address + bytes.size()));
        return;
    }
    if (address % 4 != 0) return;
    for (std::size_t offset = 0; offset + 4 <= bytes.size(); offset += 4) {
        std::uint32_t value = 0;
        std::memcpy(&value, bytes.data() + offset, 4);
        Entry e{value, queue, stamp, batch};
        e.behindCompletion = behindCompletion;
        labels.insert_or_assign(address + offset, e);
        // The recorded label supersedes this queue's queued copy of the dword.
        if (const auto q = queued.find(address + offset); q != queued.end() && q->second.queue == queue) queued.erase(q);
    }
    submitted.emplace(batch, false);
}

void LabelTable::NoteLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue, std::uint64_t batchSerial) {
    note(address, bytes, stamp, queue, batchSerial, false);
}

void LabelTable::NoteCompletionLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue, std::uint64_t batchSerial) {
    note(address, bytes, stamp, queue, batchSerial, true);
}

void LabelTable::NoteQueuedLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue) {
    if (bytes.size() < 4 || address % 4 != 0) return;
    std::lock_guard lock(mutex);
    for (std::size_t offset = 0; offset + 4 <= bytes.size(); offset += 4) {
        std::uint32_t value = 0;
        std::memcpy(&value, bytes.data() + offset, 4);
        queued.insert_or_assign(address + offset, Entry{value, queue, stamp, 0});
    }
}

void LabelTable::ForgetQueuedLabels(std::uint32_t queue) {
    std::lock_guard lock(mutex);
    for (auto it = queued.begin(); it != queued.end();) it = it->second.queue == queue ? queued.erase(it) : std::next(it);
}

void LabelTable::NoteWrite(std::uint64_t address, std::size_t bytes) {
    if (bytes == 0) return;
    std::lock_guard lock(mutex);
    // markOverwritten: every tabled dword the write touches (a dword partially covered counts).
    for (auto it = labels.lower_bound(address & ~3ull); it != labels.end() && it->first < address + bytes; ++it) it->second.overwritten = true;
}

void LabelTable::CloseLabelGroup(std::span<const std::pair<std::uint64_t, std::uint64_t>> group, std::uint64_t trackerGeneration) {
    if (trackerGeneration == 0 || group.empty()) return;
    std::lock_guard lock(mutex);
    for (const auto& [dword, stamp] : group) {
        const auto found = labels.find(dword);
        if (found == labels.end() || found->second.stamp != stamp || found->second.batch == 0) continue;
        const auto s = submitted.find(found->second.batch);
        if (s != submitted.end() && s->second) continue;
        found->second.generation = trackerGeneration;
    }
}

void LabelTable::MarkSubmitted(std::uint64_t batchSerial) {
    std::lock_guard lock(mutex);
    submitted[batchSerial] = true;
}

void LabelTable::RetireBatch(std::uint64_t batchSerial) {
    std::lock_guard lock(mutex);
    for (auto it = labels.begin(); it != labels.end();) it = it->second.batch == batchSerial ? labels.erase(it) : std::next(it);
    submitted.erase(batchSerial);
}

std::optional<LabelHit> LabelTable::Lookup(std::uint64_t address, std::size_t bytes, std::uint64_t afterStamp, std::uint32_t callerQueue, LabelRefusal* refusal) const {
    if (refusal != nullptr) *refusal = LabelRefusal::None;
    std::lock_guard lock(mutex);
    if ((labels.empty() && queued.empty()) || (bytes != 4 && bytes != 8) || address % 4 != 0) return std::nullopt;
    LabelHit hit{0, 0, 0, false, std::numeric_limits<std::uint64_t>::max()};
    const auto refuse = [&](LabelRefusal reason, const Entry& entry) -> std::optional<LabelHit> {
        if (refusal != nullptr) *refusal = entry.behindCompletion ? LabelRefusal::BehindCompletion : reason;
        return std::nullopt;
    };
    for (std::size_t offset = 0; offset < bytes; offset += 4) {
        const auto dword = address + offset;
        const Entry* entry = nullptr;
        if (const auto own = queued.find(dword); own != queued.end() && own->second.queue == callerQueue) {
            entry = &own->second;
        } else if (const auto found = labels.find(dword); found != labels.end()) {
            entry = &found->second;
        }
        if (entry == nullptr) return std::nullopt;
        if (entry->stamp <= afterStamp) {
            if (!lateTrust) return refuse(LabelRefusal::TrustOff, *entry);
            if (entry->batch == 0) return refuse(LabelRefusal::Queued, *entry);
            if (entry->overwritten) return refuse(LabelRefusal::Overwritten, *entry);
            if (entry->generation == 0) return refuse(LabelRefusal::Unclosed, *entry);
            hit.late = true;
            hit.generation = std::min(hit.generation, entry->generation);
        }
        hit.value |= static_cast<std::uint64_t>(entry->value) << (offset * 8u);
        if (offset == 0) {
            hit.queue = entry->queue;
            hit.stamp = entry->stamp;
        }
    }
    if (!hit.late) hit.generation = 0;
    return hit;
}

bool LabelTable::PendingLabelIn(std::uint64_t address, std::size_t bytes) const {
    std::lock_guard lock(mutex);
    const auto any = [&](const std::map<std::uint64_t, Entry>& m) {
        const auto it = m.lower_bound(address & ~3ull);
        return it != m.end() && it->first < address + bytes;
    };
    return any(labels) || any(queued);
}

std::size_t LabelTable::Size() const {
    std::lock_guard lock(mutex);
    return labels.size();
}

int DecideLabelWrite(const LabelWriteFacts& f) {
    if (!f.recorderPresent || f.bytes == 0 || f.bytes > 65536 || f.address % 4 != 0 || f.bytes % 4 != 0) return 4;
    if (f.recorderIdle) return 1;
    if (!f.imported) return 3;
    if (f.copiedWriterOverlaps) return f.drainCompletionLabels ? 2 : 5;
    return 0;
}

}
