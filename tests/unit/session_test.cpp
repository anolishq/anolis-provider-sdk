#include "anolis/provider_sdk/session.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <random>
#include <set>
#include <string>

#include "anolis/deviceprovider/v1/status.pb.h"
#include "anolis/deviceprovider/v1/will.pb.h"
#include "anolis/provider_sdk/clock.hpp"

// The session reducer (capability will, semantics §13), stage 1: the observe
// regime. Where the controller-loss model (anolis tools/controller-loss,
// MC_observe.cfg) covers a case, the test names the model action it follows
// and the invariant it checks: a session is raised to observe by ObserveArm,
// the model's Silence and Heartbeat actions are not enabled in state Legacy (an
// observe loss changes no state), and EofWithoutRelease takes its Legacy
// branch: the session leaves through the provider's own exit stop and runs no
// will call (LegacyKeepsExitStop). Invariants under test: TypeOK,
// NoOrdinaryInEpisode (authority is never revoked: the state stays Legacy),
// NoWillInStop and AtMostOnce (no will call ever runs), LegacyKeepsExitStop,
// and the regime rule RegimeOnlyRises. The model has no generations and does
// not time observe-regime silence, and its ReloadObserve needs the enforce
// regime, which stage 1 cannot reach: the SetWill refusals, generations, the
// timer and the episode reports come from §13.2-§13.4, not from the model.

namespace sdk = anolis::provider_sdk;
namespace session = anolis::provider_sdk::session;
namespace adpp = anolis::deviceprovider::v1;

using std::chrono::milliseconds;

namespace {

// `ms` milliseconds into a session, on both clocks.
sdk::Instant at(int64_t ms) {
    const std::chrono::steady_clock::time_point steady_start{std::chrono::hours{1}};
    const std::chrono::system_clock::time_point wall_start{std::chrono::seconds{1767225600}};
    return {steady_start + milliseconds{ms}, wall_start + milliseconds{ms}};
}

adpp::SetWillRequest will(uint64_t generation, adpp::Regime regime, uint32_t timeout_ms) {
    adpp::SetWillRequest req;
    req.set_generation(generation);
    req.set_regime(regime);
    req.set_heartbeat_timeout_ms(timeout_ms);
    return req;
}

adpp::SetWillRequest observe(uint64_t generation, uint32_t timeout_ms) {
    return will(generation, adpp::REGIME_OBSERVE, timeout_ms);
}

// Every field of a session, so two can be compared whole.
std::string fingerprint(const session::Session& s) {
    std::string out = std::to_string(s.state) + "/" + std::to_string(s.regime) + "/" + std::to_string(s.generation);
    out += s.will ? "/will " + std::to_string(s.will->regime) + "," + std::to_string(s.will->heartbeat_timeout_ms)
                  : "/no will";
    out += s.deadline ? "/deadline " + std::to_string(s.deadline->time_since_epoch().count()) : "/no deadline";
    out += "/episodes " + std::to_string(s.episodes);
    out += s.report ? "/report " + s.report->SerializeAsString() : "/no report";
    return out;
}

void expect_type_ok(const session::Session& s) {
    // TypeOK, restricted to what stage 1 can reach.
    EXPECT_EQ(s.state, adpp::SESSION_STATE_LEGACY);
    EXPECT_TRUE(s.regime == adpp::REGIME_LEGACY || s.regime == adpp::REGIME_OBSERVE) << adpp::Regime_Name(s.regime);
}

}  // namespace

// RestartProvider / Init: every session-local value starts afresh.
TEST(SessionReducer, ANewSessionIsLegacyWithNoTimer) {
    const session::Session s;
    expect_type_ok(s);
    EXPECT_EQ(s.regime, adpp::REGIME_LEGACY);
    EXPECT_EQ(s.generation, 0u);
    EXPECT_FALSE(s.will.has_value());
    EXPECT_FALSE(s.deadline.has_value());
    EXPECT_EQ(s.episodes, 0u);
    EXPECT_FALSE(s.report.has_value());
}

// The model's Heartbeat is not enabled without an unseen loss: a heartbeat in
// Legacy changes nothing. Semantics §13.4: LEGACY, LEGACY, generation 0.
TEST(SessionReducer, HeartbeatInLegacyChangesNothing) {
    session::Session s;
    const std::string before = fingerprint(s);
    const adpp::HeartbeatResponse hb = session::heartbeat(s, at(0));
    EXPECT_EQ(hb.state(), adpp::SESSION_STATE_LEGACY);
    EXPECT_EQ(hb.regime(), adpp::REGIME_LEGACY);
    EXPECT_EQ(hb.generation(), 0u);
    EXPECT_FALSE(hb.has_report());
    EXPECT_EQ(fingerprint(s), before);
}

// ObserveArm: regime' = observe; the state stays Legacy (UNCHANGED ps).
TEST(SessionReducer, ObserveSetWillRaisesTheRegimeAndStartsTheTimer) {
    session::Session s;
    const adpp::Status st = session::set_will(s, observe(7, 1000), at(5));
    EXPECT_EQ(st.code(), adpp::Status::CODE_OK) << st.message();
    expect_type_ok(s);
    EXPECT_EQ(s.regime, adpp::REGIME_OBSERVE);
    EXPECT_EQ(s.generation, 7u);
    ASSERT_TRUE(s.deadline.has_value());
    EXPECT_EQ(*s.deadline, at(1005).steady);

    const adpp::HeartbeatResponse hb = session::heartbeat(s, at(10));
    EXPECT_EQ(hb.state(), adpp::SESSION_STATE_LEGACY);
    EXPECT_EQ(hb.regime(), adpp::REGIME_OBSERVE);
    EXPECT_EQ(hb.generation(), 7u);
    EXPECT_FALSE(hb.has_report());
}

TEST(SessionReducer, ATimeoutOfZeroHasNoTimer) {
    session::Session s;
    ASSERT_EQ(session::set_will(s, observe(1, 0), at(0)).code(), adpp::Status::CODE_OK);
    EXPECT_EQ(s.regime, adpp::REGIME_OBSERVE);
    EXPECT_FALSE(s.deadline.has_value());
    EXPECT_FALSE(session::expire(s, at(1'000'000)));
    EXPECT_FALSE(session::heartbeat(s, at(1'000'001)).has_report());
    EXPECT_FALSE(s.deadline.has_value());
}

// §13.2: the last generation with the same will is accepted, changes nothing,
// and does not restart the timer.
TEST(SessionReducer, ARepeatIsAcceptedAndDoesNotRestartTheTimer) {
    session::Session s;
    ASSERT_EQ(session::set_will(s, observe(2, 3000), at(0)).code(), adpp::Status::CODE_OK);
    const std::string before = fingerprint(s);
    EXPECT_EQ(session::set_will(s, observe(2, 3000), at(2000)).code(), adpp::Status::CODE_OK);
    EXPECT_EQ(fingerprint(s), before);
    EXPECT_EQ(*s.deadline, at(3000).steady);

    // 4 s after the generation began, 2 s after the repeat: a loss.
    const adpp::HeartbeatResponse hb = session::heartbeat(s, at(4000));
    ASSERT_TRUE(hb.has_report());
    EXPECT_EQ(hb.report().cause(), adpp::EpisodeReport::CAUSE_HEARTBEAT_SILENCE);
}

// §13.2: a SetWill that begins a generation restarts the timer.
TEST(SessionReducer, ANewGenerationRestartsTheTimer) {
    session::Session s;
    ASSERT_EQ(session::set_will(s, observe(1, 2000), at(0)).code(), adpp::Status::CODE_OK);
    EXPECT_FALSE(session::heartbeat(s, at(0)).has_report());
    ASSERT_EQ(session::set_will(s, observe(2, 2000), at(1200)).code(), adpp::Status::CODE_OK);
    EXPECT_EQ(*s.deadline, at(3200).steady);
    // 2.4 s after the heartbeat, 1.2 s after the new generation: no loss.
    EXPECT_FALSE(session::heartbeat(s, at(2400)).has_report());

    EXPECT_TRUE(session::expire(s, at(4400)));
    const adpp::HeartbeatResponse hb = session::heartbeat(s, at(5400));
    ASSERT_TRUE(hb.has_report());
    EXPECT_EQ(hb.report().generation(), 2u);
    EXPECT_FALSE(session::heartbeat(s, at(5401)).has_report());
}

// The model's Silence is not enabled in Legacy: an observe loss changes no
// state and queues no call. §13.3: one episode, CAUSE_HEARTBEAT_SILENCE, no
// outcomes, DISPOSITION_CANCELLED in the next heartbeat's reply, once; the
// heartbeat restarts the timer, so a later silence is episode 2.
TEST(SessionReducer, ASilenceIsOneEpisodeReportedOnce) {
    session::Session s;
    ASSERT_EQ(session::set_will(s, observe(2, 1000), at(0)).code(), adpp::Status::CODE_OK);

    EXPECT_FALSE(session::expire(s, at(999)));
    EXPECT_TRUE(session::expire(s, at(1000)));
    expect_type_ok(s);
    EXPECT_EQ(s.episodes, 1u);
    EXPECT_FALSE(s.deadline.has_value());        // no timer until the next heartbeat
    EXPECT_FALSE(session::expire(s, at(5000)));  // and so no second episode
    EXPECT_TRUE(session::end_of_input(s).empty());

    adpp::HeartbeatResponse hb = session::heartbeat(s, at(6000));
    EXPECT_EQ(hb.state(), adpp::SESSION_STATE_LEGACY);
    EXPECT_EQ(hb.regime(), adpp::REGIME_OBSERVE);
    ASSERT_TRUE(hb.has_report());
    const adpp::EpisodeReport& r = hb.report();
    EXPECT_EQ(r.episode(), 1u);
    EXPECT_EQ(r.generation(), 2u);
    EXPECT_EQ(r.cause(), adpp::EpisodeReport::CAUSE_HEARTBEAT_SILENCE);
    EXPECT_EQ(r.disposition(), adpp::EpisodeReport::DISPOSITION_CANCELLED);
    EXPECT_EQ(r.revision(), 1u);
    EXPECT_EQ(r.outcomes_size(), 0);
    // The loss began at the deadline.
    EXPECT_EQ(r.started_at().seconds(), 1767225601);
    EXPECT_EQ(r.started_at().nanos(), 0);

    EXPECT_FALSE(session::heartbeat(s, at(6001)).has_report());
    ASSERT_TRUE(s.deadline.has_value());
    EXPECT_EQ(*s.deadline, at(7001).steady);

    hb = session::heartbeat(s, at(8100));
    ASSERT_TRUE(hb.has_report());
    EXPECT_EQ(hb.report().episode(), 2u);
}

// A timer that fires late, or never, loses nothing: the next event declares
// the loss, stamped at the deadline.
TEST(SessionReducer, ALateTimerIsCaughtByTheNextEvent) {
    session::Session s;
    ASSERT_EQ(session::set_will(s, observe(3, 500), at(0)).code(), adpp::Status::CODE_OK);
    const adpp::HeartbeatResponse hb = session::heartbeat(s, at(10'000));
    ASSERT_TRUE(hb.has_report());
    EXPECT_EQ(hb.report().started_at().seconds(), 1767225600);
    EXPECT_EQ(hb.report().started_at().nanos(), 500'000'000);
}

namespace {

struct Refusal {
    const char* name;
    bool from_observe;  // the session is first raised to observe, generation 5
    adpp::SetWillRequest request;
};

class SessionRefusal : public ::testing::TestWithParam<Refusal> {};

adpp::SetWillRequest with_call(adpp::SetWillRequest req) {
    auto* c = req.add_calls();
    c->set_delay_ms(0);
    c->set_budget_ms(1000);
    c->mutable_call()->set_device_id("dev0");
    c->mutable_call()->set_function_id(1);
    return req;
}

// generation 1, timeout 1000, and regime 9, a value the enum does not name,
// as it would arrive on the wire.
adpp::SetWillRequest unknown_regime() {
    adpp::SetWillRequest req;
    EXPECT_TRUE(req.ParseFromString(std::string("\x08\x01\x10\xe8\x07\x20\x09", 7)));
    return req;
}

}  // namespace

// §13.2 refusals: CODE_INVALID_ARGUMENT, and the session keeps its regime, its
// generation and its timer. A regime below the session's can only be LEGACY or
// UNSPECIFIED in stage 1, which the not-sent rule refuses first.
TEST_P(SessionRefusal, IsInvalidArgumentAndChangesNothing) {
    const Refusal& p = GetParam();
    session::Session s;
    if (p.from_observe) {
        ASSERT_EQ(session::set_will(s, observe(5, 60'000), at(0)).code(), adpp::Status::CODE_OK);
    }
    const std::string before = fingerprint(s);
    const adpp::Status st = session::set_will(s, p.request, at(10));
    EXPECT_EQ(st.code(), adpp::Status::CODE_INVALID_ARGUMENT) << p.name;
    EXPECT_FALSE(st.message().empty());
    EXPECT_EQ(fingerprint(s), before) << p.name;
    expect_type_ok(s);
}

INSTANTIATE_TEST_SUITE_P(
    Stage1, SessionRefusal,
    ::testing::Values(Refusal{"UnspecifiedFromLegacy", false, will(1, adpp::REGIME_UNSPECIFIED, 1000)},
                      Refusal{"LegacyFromLegacy", false, will(1, adpp::REGIME_LEGACY, 1000)},
                      Refusal{"EnforceFromLegacy", false, will(1, adpp::REGIME_ENFORCE, 1000)},
                      Refusal{"ObserveWithCallsFromLegacy", false, with_call(observe(1, 1000))},
                      Refusal{"UnknownRegimeFromLegacy", false, unknown_regime()},
                      Refusal{"UnspecifiedFromObserve", true, will(6, adpp::REGIME_UNSPECIFIED, 60'000)},
                      Refusal{"LegacyFromObserve", true, will(6, adpp::REGIME_LEGACY, 60'000)},
                      Refusal{"EnforceFromObserve", true, will(6, adpp::REGIME_ENFORCE, 60'000)},
                      Refusal{"EnforceSameGenerationFromObserve", true, will(5, adpp::REGIME_ENFORCE, 60'000)},
                      Refusal{"ObserveWithCallsFromObserve", true, with_call(observe(6, 60'000))},
                      Refusal{"ObserveWithCallsSameGeneration", true, with_call(observe(5, 60'000))},
                      Refusal{"LowerGeneration", true, observe(4, 60'000)},
                      Refusal{"SameGenerationDifferentTimeout", true, observe(5, 60'001)}),
    [](const ::testing::TestParamInfo<Refusal>& info) { return std::string(info.param.name); });

// A SetWill that begins a generation while a loss waits to be reported keeps
// the report: the heartbeat still carries it.
TEST(SessionReducer, ANewGenerationKeepsAnUnreportedLoss) {
    session::Session s;
    ASSERT_EQ(session::set_will(s, observe(1, 100), at(0)).code(), adpp::Status::CODE_OK);
    ASSERT_TRUE(session::expire(s, at(100)));
    ASSERT_EQ(session::set_will(s, observe(2, 100), at(150)).code(), adpp::Status::CODE_OK);
    const adpp::HeartbeatResponse hb = session::heartbeat(s, at(200));
    ASSERT_TRUE(hb.has_report());
    EXPECT_EQ(hb.report().episode(), 1u);
    EXPECT_EQ(hb.report().generation(), 1u);
    EXPECT_EQ(hb.generation(), 2u);
}

// EofWithoutRelease, Legacy branch (LegacyKeepsExitStop): the SDK runs no
// will call at the end of a legacy or observe session, with or without a loss.
TEST(SessionReducer, EndOfInputRunsNothingInLegacyOrObserve) {
    session::Session s;
    EXPECT_TRUE(session::end_of_input(s).empty());
    ASSERT_EQ(session::set_will(s, observe(1, 100), at(0)).code(), adpp::Status::CODE_OK);
    EXPECT_TRUE(session::end_of_input(s).empty());
    ASSERT_TRUE(session::expire(s, at(100)));
    EXPECT_TRUE(session::end_of_input(s).empty());
}

// A random walk over every stage-1 event, checking after each step the model's
// TypeOK, NoOrdinaryInEpisode (the state never leaves Legacy, so authority is
// never revoked), RegimeOnlyRises, and NoWillInStop / AtMostOnce in their
// stage-1 form (no will call is ever handed out); and, from §13 rather than the
// model, that the generation never falls, episodes count up by one per loss,
// and each episode is reported at most once and only after its loss.
TEST(SessionReducer, RandomWalkKeepsTheObserveInvariants) {
    std::mt19937 rng(985);  // fixed seed: the walk is reproducible
    const adpp::Regime regimes[] = {adpp::REGIME_UNSPECIFIED, adpp::REGIME_LEGACY, adpp::REGIME_OBSERVE,
                                    adpp::REGIME_ENFORCE};
    const uint32_t timeouts[] = {0, 50, 200};
    for (int walk = 0; walk < 200; ++walk) {
        session::Session s;
        int64_t now_ms = 0;
        std::set<uint64_t> reported;
        for (int step = 0; step < 60; ++step) {
            const adpp::Regime regime_before = s.regime;
            const uint64_t generation_before = s.generation;
            const uint64_t episodes_before = s.episodes;
            now_ms += static_cast<int64_t>(rng() % 120);
            switch (rng() % 4) {
                case 0: {
                    const uint64_t generation = rng() % 6;
                    const adpp::Regime regime = regimes[rng() % 4];
                    const uint32_t timeout = timeouts[rng() % 3];
                    adpp::SetWillRequest req = will(generation, regime, timeout);
                    if (rng() % 8 == 0) {
                        req = with_call(req);
                    }
                    const std::string before = fingerprint(s);
                    const bool had_expired = s.deadline && at(now_ms).steady >= *s.deadline;
                    const adpp::Status st = session::set_will(s, req, at(now_ms));
                    if (st.code() != adpp::Status::CODE_OK && !had_expired) {
                        EXPECT_EQ(fingerprint(s), before);
                    }
                    break;
                }
                case 1: {
                    const adpp::HeartbeatResponse hb = session::heartbeat(s, at(now_ms));
                    EXPECT_EQ(hb.state(), adpp::SESSION_STATE_LEGACY);
                    if (hb.has_report()) {
                        EXPECT_TRUE(reported.insert(hb.report().episode()).second) << "reported twice";
                        EXPECT_LE(hb.report().episode(), s.episodes);
                        EXPECT_EQ(hb.report().disposition(), adpp::EpisodeReport::DISPOSITION_CANCELLED);
                        EXPECT_EQ(hb.report().outcomes_size(), 0);
                    }
                    EXPECT_FALSE(s.report.has_value());
                    break;
                }
                case 2:
                    session::expire(s, at(now_ms));
                    break;
                default:
                    EXPECT_TRUE(session::end_of_input(s).empty());
                    break;
            }
            expect_type_ok(s);
            EXPECT_GE(s.regime, regime_before);
            EXPECT_GE(s.generation, generation_before);
            EXPECT_LE(s.episodes - episodes_before, 1u);
            if (s.regime == adpp::REGIME_LEGACY) {
                EXPECT_FALSE(s.deadline.has_value());
                EXPECT_EQ(s.episodes, 0u);
            }
        }
    }
}
