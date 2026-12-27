#include "anolis/provider_sdk/runtime.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <istream>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "anolis/deviceprovider/v1/envelope.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"
#include "anolis/provider_sdk/handlers.hpp"
#include "anolis/provider_sdk/logging.hpp"
#include "anolis/provider_sdk/session.hpp"
#include "anolis/provider_sdk/transport.hpp"

namespace anolis::provider_sdk {
namespace {

// Fires the provider's shutdown hook on every exit from run_loop (clean EOF and
// the read/parse/write-failure returns alike) — mirrors sim's
// PhysicsShutdownGuard.
class ShutdownGuard {
public:
    explicit ShutdownGuard(const LifecycleHooks& hooks) : hooks_(hooks) {}
    ~ShutdownGuard() { hooks_.on_shutdown(); }

private:
    const LifecycleHooks& hooks_;
};

// Unties a stream for its lifetime and restores the tie after.
class TieGuard {
public:
    explicit TieGuard(std::istream& input) : input_(input), tied_(input.tie(nullptr)) {}
    TieGuard(const TieGuard&) = delete;
    TieGuard& operator=(const TieGuard&) = delete;
    ~TieGuard() { input_.tie(tied_); }

private:
    std::istream& input_;
    std::ostream* tied_;
};

// The first request's budget for LifecycleHooks::initialize: WaitReady's hint,
// or 0 (no hint) for any other request.
std::chrono::milliseconds initialize_budget(const adpp::Request& request) {
    if (!request.has_wait_ready()) {
        return std::chrono::milliseconds{0};
    }
    return std::chrono::milliseconds{request.wait_ready().max_wait_ms_hint()};
}

// A response's frame payload. A response that cannot be framed (over the cap,
// or not serializable) is replaced by a small error for the same request, and
// the loop keeps serving (framed-stdio v1 §2, §4; #50). The fallback carries
// only the request_id and a short status, so it always fits.
std::string encode_response(const adpp::Response& response) {
    std::string response_bytes;
    const bool serialized = response.SerializeToString(&response_bytes);
    if (!serialized || response_bytes.size() > transport::kMaxFrameBytes) {
        adpp::Response fallback;
        fallback.set_request_id(response.request_id());
        if (serialized) {
            fallback.mutable_status()->set_code(adpp::Status::CODE_RESOURCE_EXHAUSTED);
            fallback.mutable_status()->set_message("response of " + std::to_string(response_bytes.size()) +
                                                   " bytes exceeds the " + std::to_string(transport::kMaxFrameBytes) +
                                                   "-byte frame limit");
        } else {
            fallback.mutable_status()->set_code(adpp::Status::CODE_INTERNAL);
            fallback.mutable_status()->set_message("response could not be serialized");
        }
        response_bytes = fallback.SerializeAsString();  // empty on failure: write_frame refuses it, exit 5
    }
    return response_bytes;
}

bool is_will_request(const adpp::Request& request) { return request.has_set_will() || request.has_heartbeat(); }

// One run of the serving loop: the reading thread (serve's caller), the serial
// device executor and the silence timer.
class Loop {
public:
    Loop(std::ostream& output, ProviderRuntime& runtime, const LifecycleHooks& hooks, const Clock& clock)
        : output_(output), runtime_(runtime), hooks_(hooks), clock_(clock) {}
    Loop(const Loop&) = delete;
    Loop& operator=(const Loop&) = delete;
    ~Loop() { finish(); }

    int serve(std::istream& input);

private:
    void finish();
    bool failed() const { return write_failed_.load(); }
    void mark_failed(std::atomic<bool>& flag);

    // Reading thread.
    bool answer_will(const adpp::Request& request, const Instant& arrived);
    void enqueue(adpp::Request request);
    void release_frame();

    // Executor thread.
    void run_executor();
    void execute(const adpp::Request& request);

    // Timer thread.
    void run_timer();

    void send(const adpp::Response& response);

    std::ostream& output_;
    ProviderRuntime& runtime_;
    const LifecycleHooks& hooks_;
    const Clock& clock_;

    std::mutex write_mutex_;
    std::atomic<bool> write_failed_{false};

    // The executor's queue.
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<adpp::Request> queue_;
    bool queue_closed_ = false;

    // Shared by the three threads: the Hello gate as the reading thread sees
    // it, the controller-loss session, the frame in hand and the stop flag.
    std::mutex state_mutex_;
    std::condition_variable state_cv_;
    int pending_hellos_ = 0;  // Hellos queued and not yet answered
    bool hello_completed_ = false;
    bool will_enabled_ = false;  // the first successful Hello advertised supports_will
    session::Session session_;
    // When the frame the reading thread is handling arrived. The timer
    // declares no loss past a deadline this frame arrived before: a heartbeat
    // already read counts (semantics §13.3).
    std::optional<std::chrono::steady_clock::time_point> in_hand_;
    bool stopping_ = false;

    // The executor's own: today's loop-local flags.
    bool exec_hello_completed_ = false;
    bool initialized_ = false;

    std::thread executor_;
    std::thread timer_;
};

int Loop::serve(std::istream& input) {
    executor_ = std::thread([this] { run_executor(); });
    timer_ = std::thread([this] { run_timer(); });

    int code = 0;
    std::vector<uint8_t> frame;
    std::string io_err;
    while (true) {
        frame.clear();
        if (!transport::read_frame(input, frame, io_err)) {
            code = io_err.empty() ? 0 : 2;  // clean EOF vs read error
            break;
        }
        Instant arrived;
        {
            const std::lock_guard<std::mutex> lock(state_mutex_);
            arrived = clock_.now();
            in_hand_ = arrived.steady;
        }

        adpp::Request request;
        if (!request.ParseFromArray(frame.data(), static_cast<int>(frame.size()))) {
            release_frame();
            code = 3;
            break;
        }
        if (!is_will_request(request) || !answer_will(request, arrived)) {
            enqueue(std::move(request));
        }
        release_frame();
        if (failed()) {
            break;
        }
    }

    finish();
    return write_failed_.load() ? 5 : code;
}

// Lets the executor finish what it has, then stops the timer. Idempotent.
void Loop::finish() {
    {
        const std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_closed_ = true;
    }
    queue_cv_.notify_all();
    if (executor_.joinable()) {
        executor_.join();
    }
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        stopping_ = true;
    }
    state_cv_.notify_all();
    if (timer_.joinable()) {
        timer_.join();
    }
}

void Loop::mark_failed(std::atomic<bool>& flag) {
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        flag.store(true);
    }
    state_cv_.notify_all();
}

// SetWill or Heartbeat. False hands it to the executor, which answers it as
// before: CODE_FAILED_PRECONDITION before Hello, CODE_UNIMPLEMENTED without
// capability will.
bool Loop::answer_will(const adpp::Request& request, const Instant& arrived) {
    std::unique_lock<std::mutex> lock(state_mutex_);
    // Whether Hello succeeded is known once every queued Hello is answered.
    // Only the start of a session waits here: once a Hello has succeeded the
    // gate is open for good.
    state_cv_.wait(lock, [this] { return hello_completed_ || pending_hellos_ == 0 || failed(); });
    if (!hello_completed_ || !will_enabled_) {
        return false;
    }

    adpp::Response response;
    response.set_request_id(request.request_id());
    if (request.has_set_will()) {
        *response.mutable_status() = session::set_will(session_, request.set_will(), arrived);
        if (response.status().code() == adpp::Status::CODE_OK) {
            response.mutable_set_will();
        }
    } else {
        *response.mutable_heartbeat() = session::heartbeat(session_, arrived);
        response.mutable_status()->set_code(adpp::Status::CODE_OK);
        response.mutable_status()->set_message("ok");
    }
    in_hand_.reset();
    lock.unlock();
    state_cv_.notify_all();  // the timer's deadline may have moved

    send(response);
    return true;
}

// The queue is not bounded, so the reading thread never stops reading: a
// bound would leave a heartbeat unread behind a handler blocked on a device.
// The runtime sends one request at a time to a provider today, so the queue
// holds at most that request and the heartbeats behind it.
void Loop::enqueue(adpp::Request request) {
    if (request.has_hello()) {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        ++pending_hellos_;
    }
    {
        const std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.push_back(std::move(request));
    }
    queue_cv_.notify_one();
}

void Loop::release_frame() {
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        in_hand_.reset();
    }
    state_cv_.notify_all();
}

void Loop::run_executor() {
    while (true) {
        adpp::Request request;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this] { return !queue_.empty() || queue_closed_; });
            if (queue_.empty()) {
                return;
            }
            request = std::move(queue_.front());
            queue_.pop_front();
        }
        if (write_failed_.load()) {
            continue;  // nothing more is answered after a failed write
        }
        // An exception from a handler or hook ends the process at once, as it
        // did when it escaped the single-threaded loop: neither the reading
        // thread nor the timer may go on answering for a dead executor.
        // on_shutdown does not run.
        try {
            execute(request);
        } catch (const std::exception& e) {
            ANOLIS_PROVIDER_LOG_ERROR("run_loop",
                                      "request " << request.request_id() << " threw, terminating: " << e.what());
            std::terminate();
        } catch (...) {
            ANOLIS_PROVIDER_LOG_ERROR("run_loop",
                                      "request " << request.request_id() << " threw a non-std exception, terminating");
            std::terminate();
        }
    }
}

// One request, as the single-threaded loop handled it.
void Loop::execute(const adpp::Request& request) {
    adpp::Response response;
    response.set_request_id(request.request_id());
    response.mutable_status()->set_code(adpp::Status::CODE_INTERNAL);
    response.mutable_status()->set_message("uninitialized");

    // The provider's start-up runs once, after Hello and before the first
    // request it would answer from the inventory (anolis-protocol#76).
    if (exec_hello_completed_ && !initialized_ && !request.has_hello()) {
        initialized_ = true;
        hooks_.initialize(initialize_budget(request));
    }

    if (request.has_hello()) {
        handlers::handle_hello(request.hello(), response, runtime_);
        const bool ok = response.status().code() == adpp::Status::CODE_OK;
        if (ok) {
            exec_hello_completed_ = true;
        }
        // Written before the reading thread learns the outcome, so no
        // SetWill or Heartbeat reply overtakes the Hello reply.
        send(response);
        {
            const std::lock_guard<std::mutex> lock(state_mutex_);
            if (ok && !hello_completed_) {
                hello_completed_ = true;
                const auto& md = response.hello().metadata();
                const auto it = md.find("supports_will");
                will_enabled_ = it != md.end() && it->second == "true";
            }
            --pending_hellos_;
        }
        state_cv_.notify_all();
        return;
    } else if (!exec_hello_completed_) {
        response.mutable_status()->set_code(adpp::Status::CODE_FAILED_PRECONDITION);
        response.mutable_status()->set_message("Hello handshake required before any other request");
    } else if (request.has_wait_ready()) {
        handlers::handle_wait_ready(request.wait_ready(), response, runtime_);
        hooks_.on_wait_ready();
    } else if (request.has_list_devices()) {
        handlers::handle_list_devices(request.list_devices(), response, runtime_);
    } else if (request.has_describe_device()) {
        handlers::handle_describe_device(request.describe_device(), response, runtime_);
    } else if (request.has_read_signals()) {
        handlers::handle_read_signals(request.read_signals(), response, runtime_);
    } else if (request.has_call()) {
        handlers::handle_call(request.call(), response, runtime_);
    } else if (request.has_get_health()) {
        handlers::handle_get_health(request.get_health(), response, runtime_);
    } else {
        handlers::handle_unimplemented(response);
    }

    send(response);
}

void Loop::run_timer() {
    std::unique_lock<std::mutex> lock(state_mutex_);
    while (!stopping_) {
        const auto deadline = session_.deadline;
        if (deadline && clock_.now().steady >= *deadline) {
            if (in_hand_ && *in_hand_ < *deadline) {
                // A frame that arrived in time is being handled; it may be a
                // heartbeat.
                state_cv_.wait(lock);
                continue;
            }
            const uint32_t timeout_ms = session_.will ? session_.will->heartbeat_timeout_ms : 0;
            if (session::expire(session_, clock_.now())) {
                const uint64_t episode = session_.episodes;
                const uint64_t generation = session_.generation;
                lock.unlock();
                ANOLIS_PROVIDER_LOG_WARN("will", "controller loss: no heartbeat for "
                                                     << timeout_ms << " ms (episode " << episode << ", generation "
                                                     << generation
                                                     << "); observe regime, so nothing is revoked or run");
                lock.lock();
            }
            continue;
        }
        clock_.wait_until(state_cv_, lock, deadline);
    }
}

void Loop::send(const adpp::Response& response) {
    const std::string bytes = encode_response(response);
    std::string io_err;
    const std::lock_guard<std::mutex> lock(write_mutex_);
    if (write_failed_.load()) {
        return;
    }
    if (!transport::write_frame(output_, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), io_err)) {
        mark_failed(write_failed_);
    }
}

}  // namespace

int run_loop(std::istream& input, std::ostream& output, ProviderRuntime& runtime, const LifecycleHooks& hooks) {
    static const SystemClock clock;
    return run_loop(input, output, runtime, hooks, clock);
}

int run_loop(std::istream& input, std::ostream& output, ProviderRuntime& runtime, const LifecycleHooks& hooks,
             const Clock& clock) {
    const ShutdownGuard shutdown_guard(hooks);
    // std::cin is tied to std::cout, so every read would flush the output
    // stream from the reading thread while the executor writes to it. Untie
    // the input for the loop; writes are flushed by write_frame under the
    // write lock.
    const TieGuard tie_guard(input);
    Loop loop(output, runtime, hooks, clock);
    return loop.serve(input);
}

}  // namespace anolis::provider_sdk
