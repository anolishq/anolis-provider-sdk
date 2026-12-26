#include "anolis/provider_sdk/clock.hpp"

namespace anolis::provider_sdk {
namespace {

// ManualClock's starting point. The steady reading is an hour past the
// steady clock's epoch so that a deadline minus a timeout never underflows.
constexpr std::chrono::steady_clock::time_point kManualSteadyStart{std::chrono::hours{1}};
// 2026-01-01T00:00:00Z.
constexpr std::chrono::system_clock::time_point kManualWallStart{std::chrono::seconds{1767225600}};

}  // namespace

Instant SystemClock::now() const { return {std::chrono::steady_clock::now(), std::chrono::system_clock::now()}; }

void SystemClock::wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
                             std::optional<std::chrono::steady_clock::time_point> deadline) const {
    if (deadline) {
        cv.wait_until(lock, *deadline);
    } else {
        cv.wait(lock);
    }
}

Instant ManualClock::now() const {
    const std::chrono::nanoseconds elapsed{elapsed_ns_.load()};
    return {kManualSteadyStart + elapsed,
            kManualWallStart + std::chrono::duration_cast<std::chrono::system_clock::duration>(elapsed)};
}

void ManualClock::wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
                             std::optional<std::chrono::steady_clock::time_point> deadline) const {
    if (deadline && now().steady >= *deadline) {
        return;
    }
    cv.wait_for(lock, std::chrono::milliseconds{1});
}

void ManualClock::advance(std::chrono::nanoseconds by) { elapsed_ns_.fetch_add(by.count()); }

}  // namespace anolis::provider_sdk
