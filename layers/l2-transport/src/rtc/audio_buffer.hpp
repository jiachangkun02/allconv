#pragma once

#include "transport/rtc.hpp"

#include <deque>
#include <stdexcept>
#include <utility>

namespace meili::transport::detail {

// Protected by the peer state lock. Flush detaches one packet at a time so
// terminal callbacks can retire the rest without waiting for a network write.
class AudioBuffer {
public:
    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::milliseconds;

    const RtcAudioBufferStats& stats() const { return stats_; }

    void begin(std::size_t capacity, Milliseconds max_age) {
        if (!capacity || capacity > 64 || max_age <= Milliseconds::zero())
            throw std::invalid_argument("invalid RTC audio buffer limits");
        if (stats_.active) throw std::logic_error("RTC audio already paused");
        queue_.emplace();
        capacity_ = capacity;
        max_age_ = max_age;
        stats_.active = true;
    }

    void push(const RtcBytes& packet, Clock::time_point now) {
        queue_->emplace_back(now, packet);
        ++stats_.accepted;
        ++stats_.pending;
        expire(now);
        if (queue_->size() > capacity_) {
            queue_->pop_front();
            --stats_.pending;
            ++stats_.evicted;
        }
    }

    std::optional<RtcBytes> take(Clock::time_point now) {
        expire(now);
        if (queue_->empty()) {
            cancel();
            return {};
        }
        auto packet = std::move(queue_->front().second);
        queue_->pop_front();
        return packet;
    }

    // The in-flight packet remains pending across a concurrent close.
    void complete(bool sent) {
        --stats_.pending;
        if (sent) ++stats_.sent;
        else {
            ++stats_.discarded;
            cancel();
        }
    }

    void cancel() {
        if (!queue_) return;
        stats_.pending -= queue_->size();
        stats_.discarded += queue_->size();
        queue_.reset();
        stats_.active = false;
    }

private:
    void expire(Clock::time_point now) {
        while (!queue_->empty() &&
               std::chrono::duration_cast<Milliseconds>(now - queue_->front().first) >= max_age_) {
            queue_->pop_front();
            --stats_.pending;
            ++stats_.expired;
        }
    }

    RtcAudioBufferStats stats_;
    std::size_t capacity_ = 0;
    Milliseconds max_age_{};
    std::optional<std::deque<std::pair<Clock::time_point, RtcBytes>>> queue_;
};
} // namespace meili::transport::detail
