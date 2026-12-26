#include "anolis/provider_sdk/handlers.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "anolis/provider_sdk/call_validation.hpp"
#include "anolis/provider_sdk/echo_internal.hpp"
#include "anolis/provider_sdk/transport.hpp"  // kMaxFrameBytes for the Hello metadata
#include "anolis/provider_sdk/values.hpp"     // make_bool_val for the call `accepted` result

namespace anolis::provider_sdk::handlers {
namespace {

void set_status(adpp::Response& response, adpp::Status::Code code, const std::string& message) {
    response.mutable_status()->set_code(code);
    response.mutable_status()->set_message(message);
}

void set_status_ok(adpp::Response& response) { set_status(response, adpp::Status::CODE_OK, "ok"); }

using internal::echo;  // request fields quoted in error messages are bounded (#50)

// §8.4 deadlines. A deadline is a google.protobuf.Timestamp, an absolute UTC
// time, compared against the wall clock as the Python SDK does. A valid
// Timestamp lies in 0001-01-01T00:00:00Z ..= 9999-12-31T23:59:59.999999999Z.
constexpr int64_t kMinTimestampSeconds = -62135596800;
constexpr int64_t kMaxTimestampSeconds = 253402300799;
constexpr int32_t kMaxTimestampNanos = 999'999'999;

bool is_valid_timestamp(const google::protobuf::Timestamp& ts) {
    return ts.seconds() >= kMinTimestampSeconds && ts.seconds() <= kMaxTimestampSeconds && ts.nanos() >= 0 &&
           ts.nanos() <= kMaxTimestampNanos;
}

// -1, 0 or 1 as the wall clock now is before, at or after `deadline`.
int compare_now_to(const google::protobuf::Timestamp& deadline) {
    const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
    const auto secs = std::chrono::floor<std::chrono::seconds>(since_epoch);
    const int64_t now_s = secs.count();
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch - secs).count();
    if (now_s != deadline.seconds()) {
        return now_s < deadline.seconds() ? -1 : 1;
    }
    if (now_ns != deadline.nanos()) {
        return now_ns < deadline.nanos() ? -1 : 1;
    }
    return 0;
}

// Provider health derived from the readiness snapshot: DEGRADED if any configured
// device failed to initialize, else OK. (Lifted from sim's make_provider_health;
// the SDK owns it so every provider reports health identically.)
adpp::ProviderHealth make_provider_health(const ReadinessReport& report, const ProviderRuntime& runtime) {
    adpp::ProviderHealth health;
    const std::size_t initialized = report.successful_device_ids.size();
    const std::size_t inferred_failed = report.configured_device_count > static_cast<int>(initialized)
                                            ? static_cast<std::size_t>(report.configured_device_count) - initialized
                                            : 0U;
    const std::size_t failed =
        report.failed_devices.size() > inferred_failed ? report.failed_devices.size() : inferred_failed;

    if (failed > 0U) {
        health.set_state(adpp::ProviderHealth::STATE_DEGRADED);
        health.set_message("startup degraded: " + std::to_string(failed) + " of " +
                           std::to_string(report.configured_device_count) + " devices failed to initialize");
    } else {
        health.set_state(adpp::ProviderHealth::STATE_OK);
        health.set_message("ok");
    }

    auto& metrics = *health.mutable_metrics();
    metrics["impl"] = report.provider_impl;
    metrics["startup_policy"] = report.startup_policy;
    metrics["startup_configured_devices"] = std::to_string(report.configured_device_count);
    metrics["startup_initialized_devices"] = std::to_string(initialized);
    metrics["startup_failed_devices"] = std::to_string(failed);

    // ezo#88: merge the provider's aggregate metrics + optional state override.
    // The fixed lifecycle keys above win on collision (a provider must not
    // redefine them); the state override is escalate-only by contract, so it can
    // report DEGRADED the startup report can't but does not un-degrade a
    // startup-degraded provider.
    const ProviderHealthExtra extra = runtime.provider_health();
    for (const auto& [key, value] : extra.metrics) {
        if (metrics.find(key) == metrics.end()) {
            metrics[key] = value;
        }
    }
    // Escalate-only, enforced: the override may only make the state worse (state
    // enum values are monotone OK<DEGRADED<FAULT), so a provider can report
    // DEGRADED the startup report can't but can never un-degrade a
    // startup-degraded provider. STATE_UNSPECIFIED (proto3 zero) is ignored. The
    // message rides the state override so an ignored escalation cannot leave a
    // contradictory message (DEGRADED state + "all ok"). An override at the
    // state already computed is consistent with it and says why, so its message
    // applies (#51). A message with no state override is a plain annotation and
    // applies.
    if (extra.state && *extra.state != adpp::ProviderHealth::STATE_UNSPECIFIED && *extra.state >= health.state()) {
        health.set_state(*extra.state);
        if (extra.message) {
            health.set_message(*extra.message);
        }
    } else if (extra.message && !extra.state) {
        health.set_message(*extra.message);
    }
    return health;
}

// Per-device health for `device_ids`, cross-referenced with the readiness
// snapshot: UNREACHABLE (with the failure reason) for ids that failed to
// initialize, OK otherwise. The caller passes the device set to cover — the LIVE
// inventory, not just the startup report — because a provider can expose live
// devices that were never in the startup report (e.g. a synthetic control
// channel), and inventory.proto requires list_devices(include_health) to carry a
// health entry for every listed device.
std::vector<adpp::DeviceHealth> make_device_health(const std::vector<std::string>& device_ids,
                                                   const ReadinessReport& report, const ProviderRuntime& runtime) {
    std::unordered_map<std::string, const ReadinessReport::DeviceFailure*> failed;
    for (const auto& failure : report.failed_devices) {
        failed.emplace(failure.device_id, &failure);
    }
    std::vector<adpp::DeviceHealth> out;
    out.reserve(device_ids.size());
    for (const auto& id : device_ids) {
        adpp::DeviceHealth dh;
        dh.set_device_id(id);
        const auto it = failed.find(id);
        if (it != failed.end()) {
            // A device that failed to initialize couldn't be brought up/reached —
            // UNREACHABLE is the accurate state (FAULT is for a device that came up
            // but reported an internal fault).
            dh.set_state(adpp::DeviceHealth::STATE_UNREACHABLE);
            dh.set_message(it->second->reason);
        } else {
            dh.set_state(adpp::DeviceHealth::STATE_OK);
            dh.set_message("ok");
        }
        // SDK#9: merge the provider's per-device enrichment (one call/device,
        // covers live AND failed/missing ids). Presence guards keep wire output
        // unchanged for non-overriding providers: an empty map never materializes
        // the metrics field, and last_seen is set only when the optional is
        // engaged (so devices aren't stamped with an epoch-0 "last seen 1970").
        const DeviceHealthExtra extra = runtime.device_health(id);
        if (!extra.metrics.empty()) {
            auto& dst = *dh.mutable_metrics();
            for (const auto& [key, value] : extra.metrics) {
                dst[key] = value;
            }
        }
        if (extra.last_seen) {
            *dh.mutable_last_seen() = *extra.last_seen;
        }
        // ezo#87: apply the provider's per-device state override last, so it wins
        // over the readiness-derived state above (the provider is authoritative
        // about a live device's FAULT/STALE state). Disengaged leaves the state
        // and message set above unchanged.
        if (extra.state && *extra.state != adpp::DeviceHealth::STATE_UNSPECIFIED) {
            dh.set_state(*extra.state);
        }
        if (extra.message) {
            dh.set_message(*extra.message);
        }
        out.push_back(std::move(dh));
    }
    return out;
}

}  // namespace

void handle_hello(const adpp::HelloRequest& request, adpp::Response& response, const ProviderRuntime& runtime) {
    const ProviderMetadata meta = runtime.metadata();

    if (request.protocol_version() != meta.protocol_version) {
        set_status(response, adpp::Status::CODE_FAILED_PRECONDITION,
                   "unsupported protocol_version; expected " + meta.protocol_version);
        return;
    }

    auto* hello = response.mutable_hello();
    hello->set_protocol_version(meta.protocol_version);
    hello->set_provider_name(meta.name);
    hello->set_provider_version(meta.version);

    auto& md = *hello->mutable_metadata();
    // run_loop always serves WaitReady; a provider may still say otherwise.
    md["supports_wait_ready"] = "true";
    for (const auto& [key, value] : meta.hello_extra) {
        md[key] = value;
    }
    // Written last: the SDK implements these, so hello_extra cannot claim others.
    md["transport"] = "stdio+uint32_le";
    md["max_frame_bytes"] = std::to_string(transport::kMaxFrameBytes);
    md["supports_deadlines"] = "true";  // §8.4, enforced in handle_call
    // Capability will (semantics §13): only the SDK implements it, so only
    // ProviderMetadata::supports_will can claim it. Absent means "false".
    if (meta.supports_will) {
        md["supports_will"] = "true";
    } else {
        md.erase("supports_will");
    }

    set_status_ok(response);
}

void handle_wait_ready(const adpp::WaitReadyRequest& /*request*/, adpp::Response& response,
                       const ProviderRuntime& runtime) {
    const ReadinessReport report = runtime.readiness();
    const ProviderMetadata meta = runtime.metadata();

    auto& diag = *response.mutable_wait_ready()->mutable_diagnostics();
    diag["device_count"] = std::to_string(report.successful_device_ids.size());
    diag["startup_policy"] = report.startup_policy;
    diag["startup_configured_devices"] = std::to_string(report.configured_device_count);
    diag["startup_initialized_devices"] = std::to_string(report.successful_device_ids.size());
    diag["startup_failed_devices"] = std::to_string(report.failed_devices.size());
    diag["startup_degraded"] = report.failed_devices.empty() ? "false" : "true";
    diag["provider_version"] = meta.version;
    diag["provider_impl"] = report.provider_impl;
    for (const auto& [key, value] : report.extra_diagnostics) {
        diag[key] = value;
    }

    set_status_ok(response);
}

void handle_list_devices(const adpp::ListDevicesRequest& request, adpp::Response& response,
                         const ProviderRuntime& runtime) {
    auto* out = response.mutable_list_devices();
    const auto device_ids = runtime.list_device_ids();
    for (const auto& id : device_ids) {
        *out->add_devices() = runtime.device_info(id);
    }
    if (request.include_health()) {
        // Cover exactly the listed devices (the harness rejects health for any
        // device not in the inventory, and requires one entry per listed device).
        // Per-device enrichment (SDK#9) is applied inside make_device_health.
        for (auto& health : make_device_health(device_ids, runtime.readiness(), runtime)) {
            *out->add_device_health() = std::move(health);
        }
    }
    set_status_ok(response);
}

void handle_describe_device(const adpp::DescribeDeviceRequest& request, adpp::Response& response,
                            const ProviderRuntime& runtime) {
    if (request.device_id().empty()) {
        set_status(response, adpp::Status::CODE_INVALID_ARGUMENT, "device_id is required");
        return;
    }
    if (!runtime.has_device(request.device_id())) {
        set_status(response, adpp::Status::CODE_NOT_FOUND, "unknown device_id: " + echo(request.device_id()));
        return;
    }
    auto* out = response.mutable_describe_device();
    *out->mutable_device() = runtime.device_info(request.device_id());
    *out->mutable_capabilities() = runtime.capabilities(request.device_id());
    set_status_ok(response);
}

void apply_min_timestamp(const adpp::ReadSignalsRequest& request, adpp::ReadSignalsResponse& out) {
    if (!request.has_min_timestamp()) {
        return;
    }
    const auto& min_ts = request.min_timestamp();
    for (auto& value : *out.mutable_values()) {
        const auto& ts = value.timestamp();
        const bool older =
            ts.seconds() < min_ts.seconds() || (ts.seconds() == min_ts.seconds() && ts.nanos() < min_ts.nanos());
        // An unmet freshness hint only downgrades a currently-OK value to STALE; it
        // must NOT mask a FAULT/UNKNOWN/UNSPECIFIED value (STALE understates "broken"
        // as "usable but old"). #10.
        if (older && value.quality() == adpp::SignalValue::QUALITY_OK) {
            value.set_quality(adpp::SignalValue::QUALITY_STALE);
        }
    }
}

void handle_read_signals(const adpp::ReadSignalsRequest& request, adpp::Response& response, ProviderRuntime& runtime) {
    if (request.device_id().empty()) {
        set_status(response, adpp::Status::CODE_INVALID_ARGUMENT, "device_id is required");
        return;
    }
    if (!runtime.has_device(request.device_id())) {
        set_status(response, adpp::Status::CODE_NOT_FOUND, "unknown device_id: " + echo(request.device_id()));
        return;
    }

    std::vector<std::string> ids(request.signal_ids().begin(), request.signal_ids().end());

    // §7.4: choose ONE consistent unknown-signal policy. Fail the whole read with
    // NOT_FOUND if ANY explicitly requested id is unknown (never partial). Empty
    // signal_ids means the default set (§7.2) and skips this check.
    if (!ids.empty()) {
        const auto caps = runtime.capabilities(request.device_id());
        std::unordered_set<std::string> known;
        known.reserve(static_cast<std::size_t>(caps.signals_size()));
        for (const auto& sig : caps.signals()) {
            known.insert(sig.signal_id());
        }
        for (const auto& id : ids) {
            if (known.find(id) == known.end()) {
                set_status(response, adpp::Status::CODE_NOT_FOUND,
                           "unknown signal_id '" + echo(id) + "' for device '" + echo(request.device_id()) + "'");
                return;
            }
        }
    }

    const AdapterReadResult result = runtime.read(request.device_id(), ids);
    if (!result.ok) {
        set_status(response, result.error_code, result.error_message);
        return;
    }

    auto* out = response.mutable_read_signals();
    out->set_device_id(request.device_id());
    for (const auto& value : result.values) {
        *out->add_values() = value;
    }
    apply_min_timestamp(request, *out);
    set_status_ok(response);
}

void handle_call(const adpp::CallRequest& request, adpp::Response& response, ProviderRuntime& runtime) {
    if (request.device_id().empty()) {
        set_status(response, adpp::Status::CODE_INVALID_ARGUMENT, "device_id is required");
        return;
    }
    if (!runtime.has_device(request.device_id())) {
        set_status(response, adpp::Status::CODE_NOT_FOUND, "unknown device_id: " + echo(request.device_id()));
        return;
    }
    if (request.function_id() == 0 && request.function_name().empty()) {
        set_status(response, adpp::Status::CODE_INVALID_ARGUMENT, "function_id or function_name is required");
        return;
    }

    // §6.2: prefer function_id when both are set; only resolve the name when unset.
    uint32_t resolved_function_id = request.function_id();
    if (request.function_id() == 0) {
        const auto resolved = runtime.resolve_function_id(request.device_id(), request.function_name());
        if (!resolved.has_value()) {
            set_status(response, adpp::Status::CODE_NOT_FOUND,
                       "unknown function_name '" + echo(request.function_name()) + "' for device_id '" +
                           echo(request.device_id()) + "'");
            return;
        }
        resolved_function_id = *resolved;
    }

    // §8.3: check the arguments against the function's declared spec before the
    // provider sees them. A function the device does not declare is left to the
    // provider, which answers NOT_FOUND as before.
    const adpp::CapabilitySet caps = runtime.capabilities(request.device_id());
    for (const auto& spec : caps.functions()) {
        if (spec.function_id() != resolved_function_id) {
            continue;
        }
        if (const auto err = validate_call_args(spec, request.args())) {
            set_status(response, err->code, err->message);
            return;
        }
        break;
    }

    // §8.4, after the checks above (device, function name, and the §8.3
    // arguments of a declared function): a malformed deadline is
    // INVALID_ARGUMENT, and one already reached is DEADLINE_EXCEEDED, without
    // calling the provider. An undeclared function_id is the provider's to
    // reject, so here the deadline is reported first; the Python SDK, which
    // knows every function, answers NOT_FOUND instead.
    const bool has_deadline = request.has_deadline();
    if (has_deadline) {
        if (!is_valid_timestamp(request.deadline())) {
            set_status(response, adpp::Status::CODE_INVALID_ARGUMENT, "deadline is not a valid timestamp");
            return;
        }
        if (compare_now_to(request.deadline()) >= 0) {
            set_status(response, adpp::Status::CODE_DEADLINE_EXCEEDED,
                       "deadline expired before the call started; nothing was done");
            return;
        }
    }

    // CallRequest.args is already a ValueMap (the wire type) — pass it through.
    const AdapterCallResult result = runtime.call(request.device_id(), resolved_function_id, request.args());
    if (!result.ok) {
        set_status(response, result.error_code, result.error_message);
        return;
    }

    // §8.4: the SDK does not interrupt a running call. If the deadline passed
    // while it ran, the call completed, so answer DEADLINE_EXCEEDED, say its
    // effects may have happened, and send no results.
    if (has_deadline && compare_now_to(request.deadline()) > 0) {
        set_status(response, adpp::Status::CODE_DEADLINE_EXCEEDED,
                   "deadline expired while the call ran; it completed, so its effects may have happened");
        (*response.mutable_status()->mutable_details())["side_effects"] = "possible";
        return;
    }

    auto* out = response.mutable_call();
    out->set_device_id(request.device_id());
    // §8: a function's declared results when the provider returns them, and only
    // those (the harness rejects undeclared keys); otherwise the constant
    // `accepted = true` that providers without results have always sent.
    if (result.results.empty()) {
        (*out->mutable_results())["accepted"] = make_bool_val(true);
    } else {
        *out->mutable_results() = result.results;
    }
    set_status_ok(response);
}

void handle_get_health(const adpp::GetHealthRequest& /*request*/, adpp::Response& response,
                       const ProviderRuntime& runtime) {
    const ReadinessReport report = runtime.readiness();
    auto* out = response.mutable_get_health();
    *out->mutable_provider() = make_provider_health(report, runtime);

    // Health for the live inventory, plus any startup-failed devices that are no
    // longer live (so get_health still surfaces a device that failed to init).
    std::vector<std::string> ids = runtime.list_device_ids();
    std::unordered_set<std::string> live(ids.begin(), ids.end());
    for (const auto& failure : report.failed_devices) {
        if (live.find(failure.device_id) == live.end()) {
            ids.push_back(failure.device_id);
        }
    }
    for (auto& health : make_device_health(ids, report, runtime)) {
        *out->add_devices() = std::move(health);
    }
    set_status_ok(response);
}

void handle_unimplemented(adpp::Response& response, const std::string& message) {
    set_status(response, adpp::Status::CODE_UNIMPLEMENTED, message);
}

}  // namespace anolis::provider_sdk::handlers
