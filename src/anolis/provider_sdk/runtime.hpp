#pragma once

// The provider-runtime seam + the generic ADPP request loop (spine, D.3b).
//
// `ProviderRuntime` is the non-templated interface the spine consumes: its
// `read`/`call` return the NEUTRAL result types (D1), so the provider's hardware
// handle, its per-type dispatch (its own table, or the optional
// DeviceAdapter<HandleT>) and handle acquisition stay inside its implementation
// (per #53). The spine never names HandleT. `run_loop` owns the
// §3.2 Hello-gate, the request dispatch, and the exit codes; the provider's
// main() shrinks to: parse CLI -> init -> construct its ProviderRuntime + hooks
// -> return run_loop(...). A virtual interface (not a template) is right here:
// the loop is stdio-I/O-bound, so the per-request vtable cost is irrelevant and
// the spine compiles once.

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "anolis/deviceprovider/v1/health.pb.h"
#include "anolis/deviceprovider/v1/types.pb.h"
#include "anolis/provider_sdk/clock.hpp"
#include "anolis/provider_sdk/result.hpp"  // adpp alias, AdapterReadResult/AdapterCallResult, ValueMap

namespace anolis::provider_sdk {

// Provider identity advertised in the Hello handshake.
struct ProviderMetadata {
    std::string name;                     // e.g. "anolis-provider-sim"
    std::string version;                  // provider version string
    std::string protocol_version = "v1";  // the ADPP protocol version
    // Extra Hello metadata keys. The SDK sets transport, max_frame_bytes,
    // supports_deadlines and supports_will itself, and they cannot be
    // overridden here; it sets supports_wait_ready to "true", which an entry
    // here replaces.
    std::map<std::string, std::string> hello_extra;
    // Capability will (semantics §13, provisional), observe regime only. When
    // true, Hello advertises supports_will="true" and run_loop answers
    // SetWill and Heartbeat itself: it times heartbeat silence and reports it,
    // and revokes and runs nothing. When false, the default, the key is
    // absent and both requests are answered CODE_UNIMPLEMENTED, as before.
    // A provider that sets it lists "will" in its conformance manifest's
    // capabilities.
    bool supports_will = false;
};

// Startup/readiness snapshot projected into wait_ready/health responses.
struct ReadinessReport {
    struct DeviceFailure {
        std::string device_id;
        std::string type;
        std::string reason;
    };

    bool ready = true;
    int configured_device_count = 0;
    std::vector<std::string> successful_device_ids;
    std::vector<DeviceFailure> failed_devices;
    std::string startup_policy;                            // free-form, e.g. "strict"/"degraded"
    std::string provider_impl;                             // e.g. "sim"/"ezo"/"bread"
    std::map<std::string, std::string> extra_diagnostics;  // provider-specific extras
};

// Per-device health enrichment a provider may supply (SDK#9). The SDK merges it
// into each DeviceHealth it emits: `metrics` into DeviceHealth.metrics, and
// `last_seen` into the structured DeviceHealth.last_seen field only when engaged.
// Both members default to "absent" so a non-overriding provider's wire output is
// unchanged (empty map => metrics untouched; nullopt => last_seen left unset).
// Reserved metric key names and their semantics: docs/metrics.md.
struct DeviceHealthExtra {
    std::map<std::string, std::string> metrics;
    std::optional<google::protobuf::Timestamp> last_seen;
    // Optional per-device state override (ezo#87). When engaged, it replaces the
    // SDK's readiness-derived state (OK for a live device, UNREACHABLE for a
    // startup-failed id) — e.g. FAULT for a live device whose latest read failed,
    // or STALE for a sample older than its freshness window. The provider is
    // authoritative about a live device's runtime state, which the startup
    // readiness report cannot express. Disengaged => the readiness-derived state
    // is kept, so a non-overriding provider's wire output is unchanged.
    std::optional<adpp::DeviceHealth::State> state;
    std::optional<std::string> message;
};

// Provider-level health enrichment (ezo#88). The SDK merges `metrics` into
// ProviderHealth.metrics alongside the fixed lifecycle keys (which win on
// collision), and applies the optional `state`/`message` override when engaged.
// The override is escalate-only by contract: a provider engages it to report a
// state the startup report cannot (e.g. DEGRADED when its I/O executor is
// stopped even with zero failed devices), and leaves it disengaged when healthy
// so it never un-degrades a startup-degraded provider. At the state already
// computed, its message still applies, as the reason for that state. All members default to
// "absent" so a non-overriding provider's wire output is unchanged.
struct ProviderHealthExtra {
    std::map<std::string, std::string> metrics;
    std::optional<adpp::ProviderHealth::State> state;
    std::optional<std::string> message;
};

// The seam the generic handlers + run_loop consume. The provider implements it;
// read/call acquire whatever hardware handle the provider needs and dispatch to
// its per-type code.
class ProviderRuntime {
public:
    virtual ~ProviderRuntime() = default;

    // Handshake / readiness / health.
    virtual ProviderMetadata metadata() const = 0;
    virtual ReadinessReport readiness() const = 0;

    // Per-device health enrichment (SDK#9). Defaulted so existing providers need
    // no change. Called once per device id the SDK surfaces in
    // list_devices(include_health) and get_health — for BOTH live-inventory ids
    // AND startup-failed/missing ids (which have no live handle, so an override
    // MUST tolerate an unknown id and return a default-constructed value). MUST be
    // in-process only (no live device I/O on this path): the calls run one after
    // another while a single response is built, so I/O here would cost once per
    // device before that response goes out. Hardware status that needs a device
    // read, such as a firmware watchdog's, is read on the provider's own I/O path
    // and cached; this hook reports the cached reading, with its age where the
    // metrics vocabulary defines one (docs/metrics.md, Command-watchdog state).
    // SHOULD take at most one internal snapshot so the returned metrics +
    // last_seen are one atomic view.
    virtual DeviceHealthExtra device_health(const std::string& /*device_id*/) const { return {}; }

    // Provider-level health enrichment (ezo#88). Defaulted so existing providers
    // need no change. Called once per get_health. In-process only (no device I/O)
    // and SHOULD take at most one internal snapshot so the returned metrics/state
    // are one atomic view.
    virtual ProviderHealthExtra provider_health() const { return {}; }

    // Inventory.
    virtual std::vector<std::string> list_device_ids() const = 0;
    virtual bool has_device(const std::string& device_id) const = 0;
    virtual adpp::Device device_info(const std::string& device_id) const = 0;
    virtual adpp::CapabilitySet capabilities(const std::string& device_id) const = 0;

    // Device-model dispatch (neutral results; handle acquisition is provider-local).
    virtual AdapterReadResult read(const std::string& device_id, const std::vector<std::string>& signal_ids) = 0;
    virtual AdapterCallResult call(const std::string& device_id, uint32_t function_id, const ValueMap& args) = 0;
    virtual std::optional<uint32_t> resolve_function_id(const std::string& device_id,
                                                        const std::string& function_name) const = 0;
};

// Provider-specific loop actions. All default to no-op; the SDK calls them at the
// right point in run_loop (sim: start/stop its physics ticker).
struct LifecycleHooks {
    // Runs once, after a successful Hello and before the first request after it
    // is handled (anolis-protocol#76), so a provider whose start-up is slow
    // (bread probing an unpowered bus) answers Hello at once instead of after
    // it. Normally that first request is WaitReady, and `budget` is its
    // max_wait_ms_hint; for any other request, or a hint of 0, `budget` is 0,
    // meaning no hint. The hook runs on the device executor's thread and blocks
    // the reply, so a provider SHOULD finish within a non-zero budget and
    // report what it has. SetWill and Heartbeat, which run_loop answers itself
    // when the provider supports capability will, do not run it.
    std::function<void(std::chrono::milliseconds budget)> initialize = [](std::chrono::milliseconds) {};
    std::function<void()> on_wait_ready = [] {};  // after a successful wait_ready, on the executor's thread
    std::function<void()> on_shutdown = [] {};    // on ANY exit from the loop, on its caller's thread
};

// The generic ADPP serving loop. Reads length-prefixed Request frames from
// `input`, dispatches through `runtime`, writes Response frames to `output`.
// Returns the process exit code. 0, 2 and 3 are framed-stdio v1 §4's: 0 clean
// EOF, 2 a frame/read error (including a request over the cap), 3 an
// unparseable request. 5 means a response could not be written to `output`,
// which is a failure of the output stream, not a reaction to the input. A
// response that would not fit in a frame, or fails to serialize, is not an
// exit: it is answered with CODE_RESOURCE_EXHAUSTED or CODE_INTERNAL for the
// same request_id and the loop goes on. (Exit 4, serialize error, is no longer
// returned.) `hooks.on_shutdown()` fires on every exit.
//
// Threads. The calling thread reads frames, and stamps each on arrival with
// `clock`. Every request goes, in arrival order, to one serial device executor
// thread, which runs the handlers one at a time; every ProviderRuntime method
// and the initialize and on_wait_ready hooks run there, so a provider sees one
// thread as before. The exception is capability will
// (ProviderMetadata::supports_will): the reading thread answers SetWill and
// Heartbeat itself, from the session reducer (session.hpp), and a third thread
// runs the silence timer, so a handler blocked on a device neither stops the
// timer nor delays a heartbeat's reply. Writes are serialized; ordinary
// responses keep their arrival order, and a SetWill or Heartbeat reply may
// overtake them (semantics §4). On EOF or an exit code the loop stops reading,
// lets the executor finish the requests it has, and then returns. A failed
// write is seen after the frame being read, or at EOF. An exception from a
// ProviderRuntime method or the initialize or on_wait_ready hook is logged and
// ends the process with std::terminate, as an exception escaping the loop did
// in a provider that does not catch it; on_shutdown does not run. The input
// stream is untied for the loop (std::cin is tied to std::cout), so the
// reading thread never flushes the output; the tie is restored on return.
int run_loop(std::istream& input, std::ostream& output, ProviderRuntime& runtime, const LifecycleHooks& hooks = {});
int run_loop(std::istream& input, std::ostream& output, ProviderRuntime& runtime, const LifecycleHooks& hooks,
             const Clock& clock);

}  // namespace anolis::provider_sdk
