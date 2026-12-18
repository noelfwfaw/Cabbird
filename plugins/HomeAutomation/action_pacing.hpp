#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace cabbird::plugins::home_pacing {

// Crops and ranch rewards accumulate over minutes. Batch automatic claims once a minute
// instead of sending another small group whenever the 400 ms home tick comes around.
constexpr std::uint64_t kAutoHarvestPeriodMs = 60'000;
constexpr std::uint64_t kAutoRanchPeriodMs = 60'000;
constexpr std::uint64_t kAutoRanchInitialDelayMs = 5'000;
constexpr std::uint64_t kOverflowRetryMs = 250;
constexpr std::size_t kAutoHarvestWave = 24;
constexpr std::size_t kAutoRanchWave = 16;

// The manual buttons bypass the timer, but still postpone the next automatic wave.
// A capped wave defers only briefly until its remaining items have been sent. Disabling an
// automatic action deliberately retains its cooldown, so toggling it cannot flush extra waves.
class WaveTimer {
public:
    [[nodiscard]] bool Due(std::uint64_t now) const noexcept { return !scheduled_ || now >= next_; }
    [[nodiscard]] bool Due(std::uint64_t now, bool manual) const noexcept { return manual || Due(now); }
    [[nodiscard]] bool Scheduled() const noexcept { return scheduled_; }
    void Sent(std::uint64_t now, std::uint64_t periodMs) noexcept { Schedule(now, periodMs); }
    void Defer(std::uint64_t now, std::uint64_t delayMs) noexcept { Schedule(now, delayMs); }
    void Finish(std::uint64_t now, std::uint64_t periodMs, bool overflow) noexcept {
        Schedule(now, overflow ? kOverflowRetryMs : periodMs);
    }
    void Reset() noexcept { next_ = 0; scheduled_ = false; }

private:
    static constexpr std::uint64_t SaturatingAdd(std::uint64_t a, std::uint64_t b) noexcept {
        return a > std::numeric_limits<std::uint64_t>::max() - b
            ? std::numeric_limits<std::uint64_t>::max() : a + b;
    }
    void Schedule(std::uint64_t now, std::uint64_t delayMs) noexcept {
        next_ = SaturatingAdd(now, delayMs);
        scheduled_ = true;
    }
    std::uint64_t next_{};
    bool scheduled_{};
};

} // namespace cabbird::plugins::home_pacing
