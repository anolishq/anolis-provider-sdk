#include "anolis/provider_sdk/session.hpp"

#include <string>

namespace anolis::provider_sdk::session {
namespace {

adpp::Status status(adpp::Status::Code code, const std::string& message) {
    adpp::Status s;
    s.set_code(code);
    s.set_message(message);
    return s;
}

adpp::Status refused(const std::string& message) { return status(adpp::Status::CODE_INVALID_ARGUMENT, message); }

google::protobuf::Timestamp to_timestamp(std::chrono::system_clock::time_point t) {
    const auto since_epoch = t.time_since_epoch();
    const auto secs = std::chrono::floor<std::chrono::seconds>(since_epoch);
    google::protobuf::Timestamp ts;
    ts.set_seconds(secs.count());
    ts.set_nanos(
        static_cast<int32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch - secs).count()));
    return ts;
}

// The silence timer's next deadline, counted from `now`, under the session's
// will: none in the legacy regime or with a timeout of 0.
std::optional<std::chrono::steady_clock::time_point> deadline_from(const Session& session, const Instant& now) {
    if (session.regime != adpp::REGIME_OBSERVE || !session.will || session.will->heartbeat_timeout_ms == 0) {
        return std::nullopt;
    }
    return now.steady + std::chrono::milliseconds{session.will->heartbeat_timeout_ms};
}

}  // namespace

bool expire(Session& session, const Instant& now) {
    if (!session.deadline || now.steady < *session.deadline) {
        return false;
    }
    // The loss began at the deadline, which may be before `now` when the
    // timer fired late or another event found it.
    const auto late = std::chrono::duration_cast<std::chrono::system_clock::duration>(now.steady - *session.deadline);

    session.episodes += 1;
    adpp::EpisodeReport report;
    report.set_episode(session.episodes);
    report.set_generation(session.generation);
    report.set_cause(adpp::EpisodeReport::CAUSE_HEARTBEAT_SILENCE);
    *report.mutable_started_at() = to_timestamp(now.wall - late);
    // A newer loss replaces one not yet reported; its episode number shows
    // the gap.
    session.report = report;
    // No timer until a heartbeat or a SetWill that begins a generation.
    session.deadline.reset();
    return true;
}

adpp::Status set_will(Session& session, const adpp::SetWillRequest& request, const Instant& now) {
    expire(session, now);

    const adpp::Regime regime = request.regime();
    if (regime == adpp::REGIME_UNSPECIFIED || regime == adpp::REGIME_LEGACY) {
        return refused("SetWill regime " + adpp::Regime_Name(regime) +
                       " is not sent: every session starts in the legacy regime");
    }
    if (regime == adpp::REGIME_ENFORCE) {
        return refused("this provider does not implement REGIME_ENFORCE");
    }
    if (regime != adpp::REGIME_OBSERVE) {
        return refused("unknown SetWill regime " + std::to_string(static_cast<int>(regime)));
    }
    if (request.calls_size() > 0) {
        return refused("an observe SetWill carries no calls");
    }
    // Unreachable in stage 1: only OBSERVE gets here, and a session is never
    // above it. Stage 2 needs it, once a session can be in ENFORCE.
    if (regime < session.regime) {
        return refused("SetWill regime " + adpp::Regime_Name(regime) + " is below the session's " +
                       adpp::Regime_Name(session.regime));
    }
    if (request.generation() < session.generation) {
        return refused("SetWill generation " + std::to_string(request.generation()) + " is below the last, " +
                       std::to_string(session.generation));
    }

    const Will will{regime, request.heartbeat_timeout_ms()};
    if (session.will && request.generation() == session.generation) {
        if (will == *session.will) {
            // A repeat: accepted, and the silence timer runs on.
            return status(adpp::Status::CODE_OK, "ok");
        }
        return refused("SetWill generation " + std::to_string(request.generation()) +
                       " was accepted with a different will");
    }

    // Begins a generation.
    session.generation = request.generation();
    session.regime = regime;
    session.will = will;
    session.deadline = deadline_from(session, now);
    return status(adpp::Status::CODE_OK, "ok");
}

adpp::HeartbeatResponse heartbeat(Session& session, const Instant& now) {
    expire(session, now);

    adpp::HeartbeatResponse response;
    response.set_state(session.state);
    response.set_regime(session.regime);
    response.set_generation(session.generation);
    if (session.report) {
        // The heartbeat ends the loss before any call started.
        session.report->set_disposition(adpp::EpisodeReport::DISPOSITION_CANCELLED);
        session.report->set_revision(1);
        *response.mutable_report() = *session.report;
        session.report.reset();
    }
    session.deadline = deadline_from(session, now);
    return response;
}

std::vector<adpp::WillCall> end_of_input(const Session& /*session*/) { return {}; }

}  // namespace anolis::provider_sdk::session
