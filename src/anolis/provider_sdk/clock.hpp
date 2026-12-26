#pragma once

// The clock adapter of the controller-loss machinery (capability will,
// semantics §13). The silence timer runs on a monotonic clock; the wall clock
// only stamps EpisodeReport.started_at. run_loop takes a Clock so a test can
// drive the timer with a ManualClock instead of waiting in real time.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>

namespace anolis::provider_sdk {

// One reading of both clocks.
struct Instant {
    std::chrono::steady_clock::time_point steady;
    std::chrono::system_clock::time_point wall;
};

class Clock {
public:
    virtual ~Clock() = default;

    virtual Instant now() const = 0;

    // Blocks on `cv`, whose mutex `lock` holds, until now().steady reaches
    // `deadline` (no deadline: no time limit) or `cv` is notified. It may
    // return early, so a caller re-checks its condition.
    virtual void wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
                            std::optional<std::chrono::steady_clock::time_point> deadline) const = 0;
};

// std::chrono::steady_clock and system_clock. run_loop's default.
class SystemClock final : public Clock {
public:
    Instant now() const override;
    void wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
                    std::optional<std::chrono::steady_clock::time_point> deadline) const override;
};

// A clock that moves only when advance() is called, for tests. Both readings
// start at a fixed point and move together. A waiter re-checks the time every
// millisecond of real time, so advance() needs no access to its condition
// variable.
class ManualClock final : public Clock {
public:
    Instant now() const override;
    void wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
                    std::optional<std::chrono::steady_clock::time_point> deadline) const override;

    void advance(std::chrono::nanoseconds by);

private:
    std::atomic<int64_t> elapsed_ns_{0};
};

}  // namespace anolis::provider_sdk
