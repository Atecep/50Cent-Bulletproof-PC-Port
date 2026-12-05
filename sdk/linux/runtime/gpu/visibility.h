#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gpu {

using VisibilityResult = std::function<void(uint32_t)>;

// The low 24 bits address a 16-byte report in the default physical aperture.
// nxdk binds its equivalent default aperture as DMA context 12.
inline constexpr uint32_t VisibilityReportOffset(uint32_t word, uint32_t context, uint32_t reservedBytes) {
    const uint32_t offset = word & 0xFFFFFF;
    return (word >> 24) == 1 && (context == 0 || context == 12) &&
           !(offset & 15) && offset >= reservedBytes ? offset : 0;
}

// The guest polls the final word, including for a completed count of zero.
class VisibilitySlots {
public:
    VisibilityResult Issue(uint32_t* words) {
        std::lock_guard lock(mutex_);
        const uint64_t generation = ++serial_;
        pending_[words] = generation;
        std::atomic_ref(words[3]).store(UINT32_MAX, std::memory_order_relaxed);
        return [this, words, generation](uint32_t count) {
            std::lock_guard lock(mutex_);
            const auto it = pending_.find(words);
            if (it == pending_.end() || it->second != generation) return;
            const uint64_t time = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            words[0] = uint32_t(time);
            words[1] = uint32_t(time >> 32);
            words[2] = count;
            std::atomic_ref(words[3]).store(0, std::memory_order_release);
            pending_.erase(it);
        };
    }

private:
    std::mutex mutex_;
    std::unordered_map<uint32_t*, uint64_t> pending_;
    uint64_t serial_ = 0;
};

// The renderer retires segments in command order, even when it observes their
// fences out of order. GET_REPORT snapshots a running counter without clearing it.
class VisibilityTimeline {
public:
    struct Event {
        enum Kind { Clear, Draw, Unavailable, Report } kind;
        uint32_t query = 0;
        VisibilityResult publish;
    };
    struct Segment {
        std::vector<Event> commands;
        uint32_t queries = 0;
        bool ready = false;
        std::vector<uint64_t> values;
    };
    using Ticket = std::shared_ptr<Segment>;

    void Clear() { current_.commands.push_back({Event::Clear}); }
    void Unavailable() { current_.commands.push_back({Event::Unavailable}); }
    void Report(VisibilityResult result) { current_.commands.push_back({Event::Report, 0, std::move(result)}); }
    uint32_t AddQuery() {
        const uint32_t index = current_.queries++;
        current_.commands.push_back({Event::Draw, index});
        return index;
    }
    uint32_t QueryCount() const { return current_.queries; }

    Ticket Seal() {
        if (current_.commands.empty()) return {};
        Ticket segment = std::make_shared<Segment>(std::move(current_));
        current_ = {};
        ordered_.push_back(segment);
        if (!segment->queries) {
            Complete(segment, {});
            return {};
        }
        return segment;
    }

    void Complete(const Ticket& segment, std::vector<uint64_t> values) {
        if (!segment) return;
        segment->values = std::move(values);
        segment->ready = true;
        while (!ordered_.empty() && ordered_.front()->ready) {
            const auto& done = *ordered_.front();
            for (const Event& e : done.commands) {
                switch (e.kind) {
                    case Event::Clear: count_ = 0; valid_ = true; break;
                    case Event::Unavailable: valid_ = false; break;
                    case Event::Draw:
                        if (e.query < done.values.size()) count_ += uint32_t(done.values[e.query]);
                        else valid_ = false;
                        break;
                    case Event::Report: if (valid_) e.publish(count_); break;
                }
            }
            ordered_.pop_front();
        }
    }

private:
    Segment current_;
    std::deque<Ticket> ordered_;
    uint32_t count_ = 0;
    bool valid_ = true;
};

inline bool NativeVisibilityExtent(uint32_t hostWidth, uint32_t hostHeight, uint32_t guestWidth,
                                   uint32_t guestHeight, float horizontalScale, float superX, float superY) {
    return hostWidth == guestWidth && hostHeight == guestHeight &&
           horizontalScale == 1 && superX == 1 && superY == 1;
}

}  // namespace gpu
