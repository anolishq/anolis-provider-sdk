#pragma once

// The controller-loss session reducer (capability will, semantics §13, the
// controller-loss RFC's "SDKs" section). A pure state machine: each event takes
// the Session and the Instant it happened at, and returns what to answer.
// No threads, no I/O and no clock of its own; run_loop owns those.
//
// Stage 1 implements the observe regime only. A session is in state Legacy
// with regime LEGACY or OBSERVE; an observe SetWill starts a silence timer,
// a silence makes an episode that the next heartbeat's reply reports once, and
// nothing is revoked or run. SetWill with REGIME_ENFORCE is refused.

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

#include "anolis/deviceprovider/v1/status.pb.h"
#include "anolis/deviceprovider/v1/will.pb.h"
#include "anolis/provider_sdk/clock.hpp"
#include "anolis/provider_sdk/result.hpp"  // adpp alias

namespace anolis::provider_sdk::session {

// The will a session accepted. Stage 1 accepts only an observe will, which
// carries no calls, so it is the regime and the timeout.
struct Will {
    adpp::Regime regime = adpp::REGIME_UNSPECIFIED;
    uint32_t heartbeat_timeout_ms = 0;

    bool operator==(const Will&) const = default;
};

struct Session {
    adpp::SessionState state = adpp::SESSION_STATE_LEGACY;
    // Only rises.
    adpp::Regime regime = adpp::REGIME_LEGACY;
    // The generation of the last accepted SetWill; 0 before one.
    uint64_t generation = 0;
    // The last accepted will; unset before one.
    std::optional<Will> will;
    // When the silence timer expires; unset while there is no timer (legacy,
    // a heartbeat_timeout_ms of 0, or a loss not yet followed by a heartbeat).
    std::optional<std::chrono::steady_clock::time_point> deadline;
    // Episodes on this session so far.
    uint64_t episodes = 0;
    // A loss the next heartbeat's reply reports; unset when there is none.
    std::optional<adpp::EpisodeReport> report;
};

// SetWillRequest: CODE_OK when accepted (a repeat included), otherwise
// CODE_INVALID_ARGUMENT and the session is as it was, apart from a loss whose
// deadline had already passed at `now`, which is declared first.
adpp::Status set_will(Session& session, const adpp::SetWillRequest& request, const Instant& now);

// HeartbeatRequest: the reply, carrying a pending loss once. Restarts the
// silence timer in the observe regime.
adpp::HeartbeatResponse heartbeat(Session& session, const Instant& now);

// Timer expiry: declares a loss if the deadline has passed at `now`. True when
// it declared one. The other events call it first, so a timer that fires late
// loses nothing.
bool expire(Session& session, const Instant& now);

// End of input without a release: the will calls to run. None in the legacy
// and observe regimes (semantics §13.5), the only ones stage 1 has.
std::vector<adpp::WillCall> end_of_input(const Session& session);

}  // namespace anolis::provider_sdk::session
