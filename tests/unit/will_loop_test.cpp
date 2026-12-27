#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>

#include "anolis/deviceprovider/v1/envelope.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"
#include "anolis/deviceprovider/v1/types.pb.h"
#include "anolis/deviceprovider/v1/will.pb.h"
#include "anolis/provider_sdk/clock.hpp"
#include "anolis/provider_sdk/runtime.hpp"
#include "anolis/provider_sdk/transport.hpp"

// run_loop with capability will (semantics §13), stage 1: the reading thread
// answers SetWill and Heartbeat, a timer thread times silence, and one serial
// executor runs the handlers. Driven over a blocking in-memory pipe so the
// peer can fall silent, with the real clock and with a ManualClock.

namespace sdk = anolis::provider_sdk;
namespace adpp = anolis::deviceprovider::v1;

using std::chrono::milliseconds;

namespace {

// The provider's stdin: blocks until bytes arrive or close() is called.
class InputPipe : public std::streambuf {
public:
    void write(const std::string& bytes) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            data_ += bytes;
        }
        cv_.notify_all();
    }
    void close() {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

protected:
    int_type underflow() override {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return pos_ < data_.size() || closed_; });
        if (pos_ >= data_.size()) {
            return traits_type::eof();
        }
        current_ = data_.substr(pos_);
        pos_ = data_.size();
        setg(current_.data(), current_.data(), current_.data() + current_.size());
        return traits_type::to_int_type(current_[0]);
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::string data_;
    size_t pos_ = 0;
    bool closed_ = false;
    std::string current_;  // the reader's get area
};

// A thread-safe sink that can be waited on: the provider's stdout, or stderr.
class Capture : public std::streambuf {
public:
    std::string text() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return data_;
    }

    // Waits until `done(text)` holds or `timeout` passes; the last text seen.
    template <typename Pred>
    std::optional<std::string> wait_until(Pred done, milliseconds timeout) const {
        std::unique_lock<std::mutex> lock(mutex_);
        if (cv_.wait_for(lock, timeout, [&] { return done(data_); })) {
            return data_;
        }
        return std::nullopt;
    }

protected:
    int_type overflow(int_type ch) override {
        if (!traits_type::eq_int_type(ch, traits_type::eof())) {
            append(std::string(1, traits_type::to_char_type(ch)));
        }
        return traits_type::not_eof(ch);
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        append(std::string(s, static_cast<size_t>(n)));
        return n;
    }

private:
    void append(const std::string& bytes) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            data_ += bytes;
        }
        cv_.notify_all();
    }

    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    std::string data_;
};

std::vector<adpp::Response> parse_responses(const std::string& bytes) {
    std::istringstream in(bytes);
    std::vector<adpp::Response> out;
    std::vector<uint8_t> frame;
    std::string err;
    while (sdk::transport::read_frame(in, frame, err)) {
        adpp::Response r;
        EXPECT_TRUE(r.ParseFromArray(frame.data(), static_cast<int>(frame.size())));
        out.push_back(r);
    }
    return out;
}

std::optional<adpp::Response> find_response(const std::string& bytes, uint64_t request_id) {
    for (const auto& r : parse_responses(bytes)) {
        if (r.request_id() == request_id) {
            return r;
        }
    }
    return std::nullopt;
}

std::string frame_of(const adpp::Request& req) {
    std::string bytes;
    EXPECT_TRUE(req.SerializeToString(&bytes));
    std::ostringstream out;
    std::string err;
    EXPECT_TRUE(sdk::transport::write_frame(out, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), err));
    return out.str();
}

// A provider whose call() can be held on a "device" until release().
class WillRuntime : public sdk::ProviderRuntime {
public:
    bool supports_will = true;
    std::map<std::string, std::string> hello_extra;

    sdk::ProviderMetadata metadata() const override {
        sdk::ProviderMetadata m;
        m.name = "anolis-provider-will-test";
        m.version = "1.0.0";
        m.hello_extra = hello_extra;
        m.supports_will = supports_will;
        return m;
    }
    sdk::ReadinessReport readiness() const override {
        sdk::ReadinessReport r;
        r.configured_device_count = 1;
        r.successful_device_ids = {"dev0"};
        r.provider_impl = "test";
        return r;
    }
    std::vector<std::string> list_device_ids() const override { return {"dev0"}; }
    bool has_device(const std::string& id) const override { return id == "dev0"; }
    adpp::Device device_info(const std::string&) const override { return {}; }
    adpp::CapabilitySet capabilities(const std::string&) const override { return {}; }
    sdk::AdapterReadResult read(const std::string&, const std::vector<std::string>&) override { return {}; }
    sdk::AdapterCallResult call(const std::string&, uint32_t, const sdk::ValueMap&) override {
        std::unique_lock<std::mutex> lock(mutex_);
        in_call_ = true;
        cv_.notify_all();
        cv_.wait(lock, [this] { return released_; });
        in_call_ = false;
        sdk::AdapterCallResult r;
        r.ok = true;
        return r;
    }
    std::optional<uint32_t> resolve_function_id(const std::string&, const std::string&) const override {
        return std::nullopt;
    }

    bool wait_in_call(milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [this] { return in_call_; });
    }
    void release() {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            released_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool in_call_ = false;
    bool released_ = false;
};

// run_loop on its own thread, with stderr captured for the timer's log line.
class LoopHarness {
public:
    explicit LoopHarness(const sdk::Clock& clock) : clock_(clock) {}
    LoopHarness(const LoopHarness&) = delete;
    LoopHarness& operator=(const LoopHarness&) = delete;
    ~LoopHarness() {
        if (thread_.joinable()) {
            runtime.release();
            input_.close();
            thread_.join();
        }
        if (saved_cerr_ != nullptr) {
            std::cerr.rdbuf(saved_cerr_);
        }
    }

    void start() {
        saved_cerr_ = std::cerr.rdbuf(&log);
        thread_ = std::thread([this] { exit_code_ = sdk::run_loop(in_, out_, runtime, hooks, clock_); });
    }
    void send(const adpp::Request& req) { input_.write(frame_of(req)); }

    // Sends `req` and waits for its response.
    adpp::Response exchange(const adpp::Request& req, milliseconds timeout = milliseconds{10'000}) {
        send(req);
        return wait_response(req.request_id(), timeout);
    }
    adpp::Response wait_response(uint64_t id, milliseconds timeout = milliseconds{10'000}) {
        const auto text =
            output.wait_until([id](const std::string& t) { return find_response(t, id).has_value(); }, timeout);
        EXPECT_TRUE(text.has_value()) << "no response to request " << id;
        return text ? *find_response(*text, id) : adpp::Response{};
    }
    bool has_response(uint64_t id) const { return find_response(output.text(), id).has_value(); }

    bool wait_for_loss_log(int count, milliseconds timeout) const {
        return log
            .wait_until(
                [count](const std::string& t) {
                    int n = 0;
                    for (size_t pos = t.find("controller loss"); pos != std::string::npos;
                         pos = t.find("controller loss", pos + 1)) {
                        ++n;
                    }
                    return n >= count;
                },
                timeout)
            .has_value();
    }

    int stop() {
        input_.close();
        thread_.join();
        return exit_code_;
    }

    WillRuntime runtime;
    sdk::LifecycleHooks hooks;
    Capture output;
    Capture log;

private:
    const sdk::Clock& clock_;
    InputPipe input_;
    std::istream in_{&input_};
    std::ostream out_{&output};
    std::streambuf* saved_cerr_ = nullptr;
    std::thread thread_;
    int exit_code_ = -1;
};

uint64_t g_next_id = 100;

adpp::Request hello() {
    adpp::Request req;
    req.set_request_id(g_next_id++);
    req.mutable_hello()->set_protocol_version("v1");
    req.mutable_hello()->set_client_name("test");
    return req;
}

adpp::Request heartbeat() {
    adpp::Request req;
    req.set_request_id(g_next_id++);
    req.mutable_heartbeat();
    return req;
}

adpp::Request set_will(uint64_t generation, uint32_t timeout_ms, adpp::Regime regime = adpp::REGIME_OBSERVE) {
    adpp::Request req;
    req.set_request_id(g_next_id++);
    req.mutable_set_will()->set_generation(generation);
    req.mutable_set_will()->set_heartbeat_timeout_ms(timeout_ms);
    req.mutable_set_will()->set_regime(regime);
    return req;
}

adpp::Request get_health() {
    adpp::Request req;
    req.set_request_id(g_next_id++);
    req.mutable_get_health();
    return req;
}

adpp::Request call() {
    adpp::Request req;
    req.set_request_id(g_next_id++);
    req.mutable_call()->set_device_id("dev0");
    req.mutable_call()->set_function_id(1);
    return req;
}

adpp::HeartbeatResponse beat(LoopHarness& h) {
    const adpp::Response r = h.exchange(heartbeat());
    EXPECT_EQ(r.status().code(), adpp::Status::CODE_OK) << r.status().message();
    EXPECT_TRUE(r.has_heartbeat());
    return r.heartbeat();
}

void observe(LoopHarness& h, uint64_t generation, uint32_t timeout_ms) {
    const adpp::Response r = h.exchange(set_will(generation, timeout_ms));
    ASSERT_EQ(r.status().code(), adpp::Status::CODE_OK) << r.status().message();
    EXPECT_TRUE(r.has_set_will());
}

// Runs `requests` through run_loop over string streams, synchronously.
std::vector<adpp::Response> run_through(WillRuntime& rt, const std::vector<adpp::Request>& requests) {
    std::stringstream in(std::ios::in | std::ios::out | std::ios::binary);
    std::stringstream out(std::ios::in | std::ios::out | std::ios::binary);
    for (const auto& r : requests) {
        in << frame_of(r);
    }
    EXPECT_EQ(sdk::run_loop(in, out, rt), 0);
    return parse_responses(out.str());
}

}  // namespace

// The legacy path: a provider without capability will advertises no
// supports_will, even through hello_extra, and answers SetWill and Heartbeat
// CODE_UNIMPLEMENTED in order, as before.
TEST(WillLoop, WithoutTheCapabilityNothingChanges) {
    WillRuntime rt;
    rt.supports_will = false;
    rt.hello_extra["supports_will"] = "true";
    const auto responses = run_through(rt, {hello(), heartbeat(), set_will(1, 1000), get_health()});
    ASSERT_EQ(responses.size(), 4u);
    EXPECT_EQ(responses[0].status().code(), adpp::Status::CODE_OK);
    EXPECT_EQ(responses[0].hello().metadata().count("supports_will"), 0u);
    EXPECT_EQ(responses[1].status().code(), adpp::Status::CODE_UNIMPLEMENTED);
    EXPECT_FALSE(responses[1].has_heartbeat());
    EXPECT_EQ(responses[2].status().code(), adpp::Status::CODE_UNIMPLEMENTED);
    EXPECT_EQ(responses[3].status().code(), adpp::Status::CODE_OK);
    for (size_t i = 1; i < responses.size(); ++i) {
        EXPECT_LT(responses[i - 1].request_id(), responses[i].request_id());
    }
}

TEST(WillLoop, HelloAdvertisesSupportsWillAndHeartbeatAnswersInLegacy) {
    WillRuntime rt;
    const auto responses = run_through(rt, {hello(), heartbeat()});
    ASSERT_EQ(responses.size(), 2u);
    EXPECT_EQ(responses[0].hello().metadata().at("supports_will"), "true");
    const adpp::Response& hb = responses[1];
    EXPECT_EQ(hb.status().code(), adpp::Status::CODE_OK);
    ASSERT_TRUE(hb.has_heartbeat());
    EXPECT_EQ(hb.heartbeat().state(), adpp::SESSION_STATE_LEGACY);
    EXPECT_EQ(hb.heartbeat().regime(), adpp::REGIME_LEGACY);
    EXPECT_EQ(hb.heartbeat().generation(), 0u);
    EXPECT_FALSE(hb.heartbeat().has_report());
}

// §3.2 holds for the will requests too.
TEST(WillLoop, WillRequestsBeforeHelloAreRefusedByTheGate) {
    WillRuntime rt;
    const auto responses = run_through(rt, {heartbeat(), set_will(1, 1000), hello()});
    ASSERT_EQ(responses.size(), 3u);
    EXPECT_EQ(responses[0].status().code(), adpp::Status::CODE_FAILED_PRECONDITION);
    EXPECT_EQ(responses[1].status().code(), adpp::Status::CODE_FAILED_PRECONDITION);
    EXPECT_EQ(responses[2].status().code(), adpp::Status::CODE_OK);
}

TEST(WillLoop, ARefusedSetWillCarriesNoPayloadAndChangesNothing) {
    WillRuntime rt;
    const auto responses =
        run_through(rt, {hello(), set_will(5, 60'000), set_will(6, 60'000, adpp::REGIME_ENFORCE), heartbeat()});
    ASSERT_EQ(responses.size(), 4u);
    EXPECT_EQ(responses[1].status().code(), adpp::Status::CODE_OK);
    EXPECT_EQ(responses[2].status().code(), adpp::Status::CODE_INVALID_ARGUMENT);
    EXPECT_FALSE(responses[2].has_set_will());
    EXPECT_EQ(responses[3].heartbeat().regime(), adpp::REGIME_OBSERVE);
    EXPECT_EQ(responses[3].heartbeat().generation(), 5u);
}

// The initialize hook runs before the first request the executor handles, not
// before a heartbeat the reading thread answers.
TEST(WillLoop, AHeartbeatDoesNotRunInitialize) {
    WillRuntime rt;
    int runs = 0;
    sdk::LifecycleHooks hooks;
    hooks.initialize = [&runs](milliseconds) { ++runs; };
    std::stringstream in(std::ios::in | std::ios::out | std::ios::binary);
    std::stringstream out(std::ios::in | std::ios::out | std::ios::binary);
    in << frame_of(hello()) << frame_of(heartbeat());
    EXPECT_EQ(sdk::run_loop(in, out, rt, hooks), 0);
    EXPECT_EQ(runs, 0);

    std::stringstream in2(std::ios::in | std::ios::out | std::ios::binary);
    std::stringstream out2(std::ios::in | std::ios::out | std::ios::binary);
    in2 << frame_of(hello()) << frame_of(heartbeat()) << frame_of(get_health());
    EXPECT_EQ(sdk::run_loop(in2, out2, rt, hooks), 0);
    EXPECT_EQ(runs, 1);
}

// Real time: the peer stops sending after a heartbeat. The timer thread
// declares the loss on its own, and the next heartbeat's reply reports it once.
TEST(WillLoop, SilenceIsDetectedInRealTime) {
    const sdk::SystemClock clock;
    LoopHarness h(clock);
    h.start();
    ASSERT_EQ(h.exchange(hello()).status().code(), adpp::Status::CODE_OK);
    // A 1 s timeout: the heartbeat right after the SetWill has that long to
    // be answered, ample on a loaded runner.
    observe(h, 2, 1000);
    EXPECT_FALSE(beat(h).has_report());

    EXPECT_TRUE(h.wait_for_loss_log(1, milliseconds{10'000})) << h.log.text();
    const adpp::HeartbeatResponse hb = beat(h);
    ASSERT_TRUE(hb.has_report());
    EXPECT_EQ(hb.report().episode(), 1u);
    EXPECT_EQ(hb.report().generation(), 2u);
    EXPECT_EQ(hb.report().cause(), adpp::EpisodeReport::CAUSE_HEARTBEAT_SILENCE);
    EXPECT_EQ(hb.report().disposition(), adpp::EpisodeReport::DISPOSITION_CANCELLED);
    EXPECT_EQ(hb.report().outcomes_size(), 0);
    EXPECT_FALSE(beat(h).has_report());
    EXPECT_EQ(h.stop(), 0);
}

// Other requests do not count as heartbeats (§13.3).
TEST(WillLoop, OtherRequestsDoNotCount) {
    sdk::ManualClock clock;
    LoopHarness h(clock);
    h.start();
    ASSERT_EQ(h.exchange(hello()).status().code(), adpp::Status::CODE_OK);
    observe(h, 1, 1000);
    for (int i = 0; i < 4; ++i) {
        clock.advance(milliseconds{300});
        EXPECT_EQ(h.exchange(get_health()).status().code(), adpp::Status::CODE_OK);
    }
    const adpp::HeartbeatResponse hb = beat(h);
    ASSERT_TRUE(hb.has_report());
    EXPECT_EQ(hb.report().episode(), 1u);
    EXPECT_EQ(h.stop(), 0);
}

// The controllable clock: no loss a nanosecond before the deadline, a loss at
// it, declared by the timer thread with no request from the peer.
TEST(WillLoop, SilenceIsDetectedWithAManualClock) {
    sdk::ManualClock clock;
    LoopHarness h(clock);
    h.start();
    ASSERT_EQ(h.exchange(hello()).status().code(), adpp::Status::CODE_OK);
    observe(h, 4, 1000);

    clock.advance(milliseconds{999});
    EXPECT_FALSE(h.wait_for_loss_log(1, milliseconds{50}));
    EXPECT_FALSE(beat(h).has_report());  // restarts the timer at 999 ms

    clock.advance(milliseconds{999});
    EXPECT_FALSE(h.wait_for_loss_log(1, milliseconds{50}));
    clock.advance(milliseconds{1});
    EXPECT_TRUE(h.wait_for_loss_log(1, milliseconds{10'000})) << h.log.text();

    const adpp::HeartbeatResponse hb = beat(h);
    ASSERT_TRUE(hb.has_report());
    EXPECT_EQ(hb.report().episode(), 1u);
    EXPECT_EQ(hb.report().generation(), 4u);
    // Started at 1999 ms on the clock's wall reading (2026-01-01T00:00:00Z).
    EXPECT_EQ(hb.report().started_at().seconds(), 1767225601);
    EXPECT_EQ(hb.report().started_at().nanos(), 999'000'000);

    // The heartbeat restarted the timer: a second silence is episode 2.
    clock.advance(milliseconds{1000});
    EXPECT_TRUE(h.wait_for_loss_log(2, milliseconds{10'000})) << h.log.text();
    EXPECT_EQ(beat(h).report().episode(), 2u);
    EXPECT_EQ(h.stop(), 0);
}

// §13.2: a repeat does not restart the timer; a new generation does. The
// conformance suite's two timer cases, on the controllable clock.
TEST(WillLoop, RepeatAndNewGenerationTimerRules) {
    {
        sdk::ManualClock clock;
        LoopHarness h(clock);
        h.start();
        ASSERT_EQ(h.exchange(hello()).status().code(), adpp::Status::CODE_OK);
        observe(h, 2, 3000);
        clock.advance(milliseconds{2000});
        observe(h, 2, 3000);
        clock.advance(milliseconds{2000});
        const adpp::HeartbeatResponse hb = beat(h);
        ASSERT_TRUE(hb.has_report()) << "a repeated SetWill restarted the silence timer";
        EXPECT_EQ(hb.report().cause(), adpp::EpisodeReport::CAUSE_HEARTBEAT_SILENCE);
        EXPECT_EQ(h.stop(), 0);
    }
    {
        sdk::ManualClock clock;
        LoopHarness h(clock);
        h.start();
        ASSERT_EQ(h.exchange(hello()).status().code(), adpp::Status::CODE_OK);
        observe(h, 1, 2000);
        EXPECT_FALSE(beat(h).has_report());
        clock.advance(milliseconds{1200});
        observe(h, 2, 2000);
        clock.advance(milliseconds{1200});
        EXPECT_FALSE(beat(h).has_report()) << "the SetWill that began generation 2 did not restart the timer";
        clock.advance(milliseconds{3000});
        const adpp::HeartbeatResponse hb = beat(h);
        ASSERT_TRUE(hb.has_report());
        EXPECT_EQ(hb.report().generation(), 2u);
        EXPECT_FALSE(beat(h).has_report());
        EXPECT_EQ(h.stop(), 0);
    }
}

// A handler blocked on a device neither stops the timer nor delays a
// heartbeat's reply. Its own response comes when the device returns.
TEST(WillLoop, AHandlerBlockedOnADeviceDoesNotStopTheTimer) {
    sdk::ManualClock clock;
    LoopHarness h(clock);
    h.start();
    ASSERT_EQ(h.exchange(hello()).status().code(), adpp::Status::CODE_OK);
    observe(h, 3, 1000);

    const adpp::Request blocked = call();
    h.send(blocked);
    ASSERT_TRUE(h.runtime.wait_in_call(milliseconds{10'000}));

    // Answered while the call is still blocked: it did not wait for the device.
    EXPECT_FALSE(beat(h).has_report());
    EXPECT_FALSE(h.has_response(blocked.request_id()));

    // Silent while the call is still blocked: the timer still fires.
    clock.advance(milliseconds{1000});
    EXPECT_TRUE(h.wait_for_loss_log(1, milliseconds{10'000})) << h.log.text();
    EXPECT_FALSE(h.has_response(blocked.request_id()));
    const adpp::HeartbeatResponse hb = beat(h);
    ASSERT_TRUE(hb.has_report());
    EXPECT_EQ(hb.report().generation(), 3u);

    // A request behind the blocked call waits for it, in order.
    const adpp::Request queued = get_health();
    h.send(queued);
    std::this_thread::sleep_for(milliseconds{50});
    EXPECT_FALSE(h.has_response(queued.request_id()));

    h.runtime.release();
    EXPECT_EQ(h.wait_response(blocked.request_id()).status().code(), adpp::Status::CODE_OK);
    EXPECT_EQ(h.wait_response(queued.request_id()).status().code(), adpp::Status::CODE_OK);
    EXPECT_EQ(h.stop(), 0);

    // Ordinary responses keep their arrival order; heartbeat replies may come
    // before an earlier ordinary one.
    std::vector<uint64_t> ordinary;
    for (const auto& r : parse_responses(h.output.text())) {
        if (!r.has_heartbeat() && !r.has_set_will()) {
            ordinary.push_back(r.request_id());
        }
    }
    ASSERT_GE(ordinary.size(), 2u);
    EXPECT_EQ(ordinary[ordinary.size() - 2], blocked.request_id());
    EXPECT_EQ(ordinary.back(), queued.request_id());
}

// EOF while a handler is blocked: the loop lets it finish, writes its
// response, then returns 0 and fires on_shutdown, as the sequential loop did.
TEST(WillLoop, EofWaitsForTheExecutorThenExitsZero) {
    const sdk::SystemClock clock;
    LoopHarness h(clock);
    std::atomic<bool> shutdown{false};
    h.hooks.on_shutdown = [&shutdown] { shutdown = true; };
    h.start();
    ASSERT_EQ(h.exchange(hello()).status().code(), adpp::Status::CODE_OK);
    const adpp::Request blocked = call();
    h.send(blocked);
    ASSERT_TRUE(h.runtime.wait_in_call(milliseconds{10'000}));

    std::thread releaser([&h] {
        std::this_thread::sleep_for(milliseconds{50});
        h.runtime.release();
    });
    EXPECT_EQ(h.stop(), 0);
    releaser.join();
    EXPECT_TRUE(h.has_response(blocked.request_id()));
    EXPECT_TRUE(shutdown.load());
}

namespace {

// A provider whose device call throws.
class ThrowingRuntime : public WillRuntime {
public:
    sdk::AdapterCallResult call(const std::string&, uint32_t, const sdk::ValueMap&) override {
        throw std::runtime_error("device fault");
    }
};

// run_loop over a pipe that never closes: the loop could only return at EOF,
// and the reading thread would go on answering heartbeats.
void serve_until_killed(sdk::ProviderRuntime& rt, const sdk::LifecycleHooks& hooks,
                        const std::vector<adpp::Request>& requests) {
    InputPipe pipe;
    for (const auto& r : requests) {
        pipe.write(frame_of(r));
    }
    std::istream in(&pipe);
    std::ostringstream out;
    sdk::run_loop(in, out, rt, hooks);
}

}  // namespace

// An exception from a handler ends the process at once, as it did when it
// escaped the single-threaded loop: not after the peer closes stdin, and not
// while the reading thread answers heartbeats. on_shutdown does not run; if it
// did, the child would exit 0, which is no death.
TEST(WillLoopDeathTest, AThrowingHandlerTerminatesTheProcess) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            ThrowingRuntime rt;
            sdk::LifecycleHooks hooks;
            hooks.on_shutdown = [] { std::_Exit(0); };
            serve_until_killed(rt, hooks, {hello(), set_will(1, 60'000), call(), heartbeat(), heartbeat()});
        },
        "threw, terminating: device fault");
}

TEST(WillLoopDeathTest, AThrowingHookTerminatesTheProcess) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            WillRuntime rt;
            sdk::LifecycleHooks hooks;
            hooks.initialize = [](milliseconds) { throw std::runtime_error("bus probe failed"); };
            hooks.on_shutdown = [] { std::_Exit(0); };
            serve_until_killed(rt, hooks, {hello(), get_health(), heartbeat()});
        },
        "threw, terminating: bus probe failed");
}
