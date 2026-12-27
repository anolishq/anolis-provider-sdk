#pragma once

// DeviceAdapter<HandleT> — the header-only device descriptor templated over the
// provider's hardware-session handle (D3 / anolis-protocol#53).
//
// Optional: no current provider instantiates it. sim, ezo and bread each keep
// their own per-type descriptor table and dispatch through it inside their
// ProviderRuntime::read/call.
//
// `HandleT` is a plain template type parameter (not type-erasure), so a provider
// keeps its real session type with zero virtual indirection (for example a bus
// session, or std::monostate when there is none). The provider acquires the
// handle BEFORE read/call run.
//
// `read_signals` and `call` are the REQUIRED common core, both returning neutral
// results (result.hpp). `get_capabilities` / `get_device_info` are OPTIONAL
// (nullable): null when the provider computes them elsewhere, set when it owns
// them on the descriptor.
//
// Descriptor instances are meant to be file-static PODs of function pointers.
// The per-provider taxonomy (`enum class <P>DeviceType` + `-Werror=switch`
// `adapter_for`) stays provider-local; the SDK never names a provider's device
// types.

#include <cstdint>
#include <string>
#include <vector>

#include "anolis/deviceprovider/v1/types.pb.h"
#include "anolis/provider_sdk/device_spec.hpp"
#include "anolis/provider_sdk/result.hpp"  // adpp alias, AdapterReadResult/AdapterCallResult, ValueMap

namespace anolis::provider_sdk {

template <typename HandleT>
struct DeviceAdapter {
    // REQUIRED — the common core; HandleT threads through by reference.
    AdapterReadResult (*read_signals)(HandleT& handle, const DeviceSpec& device,
                                      const std::vector<std::string>& signal_ids) = nullptr;
    AdapterCallResult (*call)(HandleT& handle, const DeviceSpec& device, uint32_t function_id,
                              const ValueMap& args) = nullptr;

    // OPTIONAL (nullable) — null when the provider computes these elsewhere; set
    // when it owns them on the descriptor.
    adpp::CapabilitySet (*get_capabilities)() = nullptr;
    adpp::Device (*get_device_info)(const DeviceSpec& device) = nullptr;
};

}  // namespace anolis::provider_sdk
