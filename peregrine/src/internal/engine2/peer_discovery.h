#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_DISCOVERY_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_DISCOVERY_H_

#include "absl/functional/any_invocable.h"
#include "absl/status/statusor.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/engine2/assumptions.h"

namespace peregrine::internal::engine2 {

// Synchronous peer discovery hook that resolves a peer endpoint to its host
// info. Invoked on `PeerConnector`'s dedicated lookup thread; see
// assumptions.h.
static_assert(assumptions::kPeerHostInfoLookupRunsOnSetupThread);
using GetPeerHostInfoFn =
    absl::AnyInvocable<absl::StatusOr<HostInfo>(const PeerId& peer)>;

// Evicts any cached host info for a peer so subsequent lookups re-fetch fresh
// data-plane endpoints (for example, after a peer restarts on new ephemeral
// ports). Invoked on the connection control thread before peer teardown
// completes, so implementations must be non-blocking.
using InvalidatePeerHostInfoFn = absl::AnyInvocable<void(const PeerId& peer)>;

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_DISCOVERY_H_
