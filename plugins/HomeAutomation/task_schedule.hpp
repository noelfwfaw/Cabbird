#pragma once

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>

namespace cabbird::plugins::home_schedule {

// The configured interval is a responsiveness floor, not the cadence for a long-running job.
// Known finish and retry times wake the task; only states without a known event keep polling.
constexpr double kLongestTaskWaitSeconds = 600.0;
constexpr double kIdleRecheckSeconds = 60.0;
constexpr double kTimerGuardSeconds = 0.5;

enum class WakeKind {
    Immediate,  // a request is awaiting its reply, or another order can be placed now
    Timed,      // a running task, finish request, or confirmation deadline supplies the time
    Idle,       // nothing is running and progress depends on an outside change
};

struct Wake {
    WakeKind kind{WakeKind::Immediate};
    double afterSeconds{};
};

inline Wake Immediate() noexcept { return {}; }

inline Wake Timed(double seconds) noexcept {
    if (!(seconds > 0.0) || !std::isfinite(seconds)) return {};
    return {WakeKind::Timed, std::min(seconds, kLongestTaskWaitSeconds)};
}

inline Wake Idle() noexcept { return {WakeKind::Idle, kIdleRecheckSeconds}; }

// Rounds a task deadline up so the first check does not land just before the game's second-resolution
// completion time. The small guard covers clock truncation and the server applying the completion.
inline double PauseSeconds(const Wake& wake, double intervalSeconds) {
    const double interval = std::clamp(intervalSeconds, 1.0, 30.0);
    switch (wake.kind) {
    case WakeKind::Timed:
        return std::clamp(std::ceil(wake.afterSeconds), 1.0, kLongestTaskWaitSeconds) + kTimerGuardSeconds;
    case WakeKind::Idle:
        return std::max(interval, kIdleRecheckSeconds) + kTimerGuardSeconds;
    case WakeKind::Immediate:
    default:
        return interval;
    }
}

// Every active job contributes its next useful check. One pending request keeps the short interval;
// otherwise the earliest finish/retry timer wins, even when it is later than the configured interval.
inline double NextPauseSeconds(std::initializer_list<Wake> tasks, double intervalSeconds) {
    double pause = std::numeric_limits<double>::infinity();
    for (const auto& task : tasks) pause = std::min(pause, PauseSeconds(task, intervalSeconds));
    return std::isfinite(pause) ? pause : std::clamp(intervalSeconds, 1.0, 30.0);
}

// Earliest positive event, used while collecting the timers inside one native tick.
class Timers {
public:
    void After(double seconds) noexcept {
        if (seconds > 0.0 && std::isfinite(seconds) && (best_ == 0.0 || seconds < best_)) best_ = seconds;
    }
    [[nodiscard]] bool Any() const noexcept { return best_ > 0.0; }
    [[nodiscard]] double Best() const noexcept { return best_; }

private:
    double best_{};
};

} // namespace cabbird::plugins::home_schedule
