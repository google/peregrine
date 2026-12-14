#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_ASSUMPTIONS_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_ASSUMPTIONS_H_

namespace peregrine::internal::engine2::assumptions {

// Assumptions about peer host info lookup.
// ---------------------------------------------------------------------------
//
// To connect to a peer, the engine needs the peer's `HostInfo`, obtained
// through `GetPeerHostInfoFn` (peer_discovery.h). In production this calls
// `Control::GetPeerHostInfo`, which is a synchronous RPC with a local cache.
//
// `TransferManager` invokes `GetPeerHostInfoFn` on a dedicated setup thread so
// app threads calling `Engine::Enqueue()` never block on network lookups.
// Lookup implementations must be bounded in time (e.g. RPC deadline) so one
// unreachable peer does not stall setup for other peers indefinitely.
inline constexpr bool kPeerHostInfoLookupRunsOnSetupThread = true;

// Assumptions about the local host info.
// ---------------------------------------------------------------------------
//
// Startup populates the local `HostInfo` before the data plane starts:
//  1. `Control::Create()` binds the gRPC server and fills in
//     `control_plane_listener` (its bound port), while rejecting RPCs until
//     `Control::Start()`.
//  2. `Engine::Create()` fills in `data_plane_listeners` and NIC inventories.
//  3. `Control::Start()` enables serving RPCs once `HostInfo` is valid.
//
// Consequently, `control_plane_listener` is already immutable before `Engine`
// starts any background thread, and all of `HostInfo` is read-only for the rest
// of the engine's lifetime without locking.
inline constexpr bool kLocalIdentityIsReadOnlyAfterControlPlaneStarts = true;

// Assumptions about channel manager callbacks and threading.
// ---------------------------------------------------------------------------
//
// `ChannelManager` reports results through two callbacks:
//  - `on_inbound_channel` (registered via `Start()`): runs on an internal I/O
//    thread once an accepted channel's handshake completes. Transfers ownership
//    of the channel to the caller.
//  - `on_done` (passed to each `Connect()` call): runs on an internal I/O
//    thread once that outbound connect finishes or fails/times out. Never runs
//    inline inside `Connect()`.
//
// Consequently, callers must ensure both callbacks:
//  - Are thread-safe (multiple transport I/O threads may invoke them
//    concurrently once more than one transport is active).
//  - Do not block, since blocking stalls I/O for all other peers.
inline constexpr bool kChannelManagerCallbacksMayRunOnAnyThread = true;

// Assumptions about setup failures.
// ---------------------------------------------------------------------------
//
// If host info lookup fails, returns a mismatched peer, or every connect for a
// peer fails with no ready channels, the engine fails all active and queued
// posts for that peer (via `PostTracker::FailPeer`) without retrying, and
// resets the peer to idle so the next post triggers setup again.
inline constexpr bool kSetupFailuresAbortQueuedPosts = true;

// Assumptions about simultaneous connects.
// ---------------------------------------------------------------------------
//
// Channels are bidirectional: an accepted inbound channel marks the peer ready
// so the receiving side skips host info lookup and outbound connects. If both
// peers connect to each other at the same time, both sets of channels (up to
// 2 * num_conns_per_peer) are kept and used rather than deduplicated.
inline constexpr bool kDuplicateChannelsAllowedOnSimultaneousConnect = true;

// Assumptions about wire FailureHeader direction.
// ---------------------------------------------------------------------------
//
// In wire protocol v1, `FailureHeader` carries only a `Handle` (no direction
// bit) and is sent strictly by the responder back to the initiator (e.g., on
// `PostInfo` parse or address resolution failure). Receiving a `FailureHeader`
// therefore always targets an initiator post. If initiator-to-responder
// `FailureHeader` frames are added later, a direction bit must be added to
// `FailureHeader` padding so same-peer handle collisions stay unambiguous.
inline constexpr bool kFailureHeaderIsResponderToInitiatorOnly = true;

}  // namespace peregrine::internal::engine2::assumptions

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_ASSUMPTIONS_H_
