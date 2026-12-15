#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_CONNECTOR_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_CONNECTOR_H_

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/engine2/channel_manager.h"
#include "peregrine/src/internal/engine2/peer_discovery.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/macro.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::internal::engine2 {

// Coordinates per-peer connection setup, active channel tracking, and
// disconnect fate-sharing on a single serialized control thread.
//
// Owns the channel manager and isolates blocking host-info lookups on a
// dedicated lookup thread so slow or unreachable peers never stall lifecycle
// events for healthy peers.
//
// Thread-safety: This class is thread-safe, except `Stop()` must not be called
// concurrently with itself or `~PeerConnector()`.
class PeerConnector final {
 public:
  // Invoked on the control thread when an inbound or outbound channel becomes
  // ready. Returns an opaque handle assigned by the caller (or
  // `kInvalidChannelId` if rejected) so later close reports can be matched
  // against the active connection generation.
  using OnChannelReadyFn = absl::AnyInvocable<ChannelId(
      const PeerId& peer, int32_t local_rail_id, std::unique_ptr<Channel> ch)>;

  // Invoked on the control thread to request asynchronous closure of remaining
  // channels for a peer entering teardown. Each active channel must report
  // completion via `OnChannelClosed()` before `OnPeerDeadFn` runs.
  using OnCloseChannelsFn = absl::AnyInvocable<void(const PeerId& peer)>;

  // Invoked on the control thread once a peer fails setup or all of its active
  // channels have confirmed closed, so the caller can clean up peer-scoped
  // state with no old channels still running.
  using OnPeerDeadFn = absl::AnyInvocable<void(const PeerId& peer)>;

  // Creates a peer connector and binds data-plane listeners on the local host
  // info without starting background threads yet. The host info, metrics, and
  // tracer must outlive the connector. When a host-info invalidation callback
  // is supplied, it runs on the control thread before peer teardown completes
  // so subsequent reconnects re-fetch fresh data-plane endpoints. Returns
  // nullptr on failure.
  static std::unique_ptr<PeerConnector> Create(
      const Config& config, HostInfo& self, EngineMetrics& metrics,
      TraceRecorder& tracer, GetPeerHostInfoFn get_peer_host_info_fn,
      InvalidatePeerHostInfoFn invalidate_peer_host_info_fn = nullptr);

  DISALLOW_COPY(PeerConnector);
  DISALLOW_MOVE(PeerConnector);

  // Stops background threads and the channel manager before destroying state.
  ~PeerConnector();

  // Registers lifecycle callbacks and starts the lookup, control, and accept
  // loops. Must be called at most once.
  void Start(OnChannelReadyFn on_channel_ready,
             OnCloseChannelsFn on_close_channels, OnPeerDeadFn on_peer_dead);

  // Stops the control and lookup threads and destroys the channel manager so
  // no further callbacks fire. Idempotent, but must not be called concurrently
  // with itself or `~PeerConnector()`. Also called by `~PeerConnector()`.
  // Callers must stop any source of `OnChannelClosed()` notifications before
  // destroying the connector.
  void Stop() ABSL_LOCKS_EXCLUDED(control_mu_, lookup_mu_);

  // Requests asynchronous connection setup for an idle peer; ignored if setup
  // is already in progress or channels are active.
  void RequestConnect(const PeerId& peer, Handle handle = kInvalidHandle,
                      const TraceContext& trace_ctx = {})
      ABSL_LOCKS_EXCLUDED(control_mu_);

  // Reports that a channel has been closed and destroyed (unexpectedly or in
  // response to `OnCloseChannelsFn`). Starts peer teardown on the first active
  // close and completes teardown once every active channel has closed.
  void OnChannelClosed(const PeerId& peer, ChannelId id)
      ABSL_LOCKS_EXCLUDED(control_mu_);

 private:
  // Events serialized on the control thread.
  struct NeedConnectEvent {
    PeerId peer;
    Handle handle = kInvalidHandle;
    TraceContext trace_ctx;
  };
  struct HostInfoResolvedEvent {
    PeerId peer;
    uint64_t epoch = 0;
    absl::StatusOr<HostInfo> host_info;
  };
  struct ConnectDoneEvent {
    PeerId peer;
    uint64_t epoch = 0;
    int32_t local_rail_id = 0;
    int32_t remote_rail_id = 0;
    absl::StatusOr<std::unique_ptr<Channel>> channel;
  };
  struct InboundChannelEvent {
    PeerId peer;
    int32_t local_rail_id = 0;
    int32_t remote_rail_id = 0;
    std::unique_ptr<Channel> channel;
  };
  struct ChannelClosedEvent {
    PeerId peer;
    ChannelId id = kInvalidChannelId;
  };
  using ControlEvent =
      std::variant<NeedConnectEvent, HostInfoResolvedEvent, ConnectDoneEvent,
                   InboundChannelEvent, ChannelClosedEvent>;

  // Trace metadata of the request that triggered cold-start peer setup.
  struct SetupTrace {
    Handle handle = kInvalidHandle;
    TraceContext trace_ctx;
  };

  // Per-peer connection lifecycle owned exclusively by the control thread.
  struct PeerConn {
    enum class State { kIdle, kResolving, kConnecting, kReady, kClosing };

    State state = State::kIdle;
    // Monotonic generation assigned from `next_epoch_` so stale async lookup
    // and connect completions from earlier generations are discarded even after
    // an idle peer is evicted and later reconnects.
    uint64_t epoch = 0;
    int pending_connects = 0;
    absl::flat_hash_set<ChannelId> channels;
    // Inbound channels arriving while old channels finish closing; replayed
    // immediately after teardown so fast-reconnecting peers are not dropped.
    std::vector<InboundChannelEvent> pending_inbound;
    std::optional<SetupTrace> setup_trace;
  };

  // Blocking peer host-info lookup request dispatched to the lookup thread.
  struct LookupRequest {
    PeerId peer;
    uint64_t epoch = 0;
  };

 private:
  PeerConnector(const Config& config, const HostInfo& self,
                TraceRecorder& tracer, GetPeerHostInfoFn get_peer_host_info_fn,
                InvalidatePeerHostInfoFn invalidate_peer_host_info_fn,
                std::unique_ptr<ChannelManager> channel_manager);

  // Appends an event for serialized processing on the control thread, dropping
  // it once shutdown has begun.
  void enqueueControlEvent(ControlEvent event) ABSL_LOCKS_EXCLUDED(control_mu_);

  // Enqueues a blocking peer host-info lookup on the lookup thread.
  void scheduleLookup(const PeerId& peer, uint64_t epoch)
      ABSL_LOCKS_EXCLUDED(lookup_mu_);

  // Runs blocking peer host-info lookups off the control thread.
  void lookupLoop();

  // Serializes all peer connection lifecycle transitions on one thread.
  void controlLoop();

  // Control-thread event handlers.
  void handleEvent(NeedConnectEvent event);
  void handleEvent(HostInfoResolvedEvent event);
  void handleEvent(ConnectDoneEvent event);
  void handleEvent(InboundChannelEvent event);
  void handleEvent(ChannelClosedEvent event);

  // Invokes the channel-ready callback and tracks the returned channel handle.
  void onChannelReady(const PeerId& peer, PeerConn& conn, int32_t local_rail_id,
                      std::unique_ptr<Channel> ch);

  // Evicts a peer's control-plane state so stale async completions are ignored,
  // invalidates any cached host info so retries re-fetch fresh endpoints, and
  // invokes the peer-dead callback.
  void teardownPeer(PeerId peer);

  // Channel manager inbound callback entry point.
  void onInboundChannel(const PeerId& peer, int32_t local_rail_id,
                        int32_t remote_rail_id, std::unique_ptr<Channel> ch);

 private:
  const Config config_;
  const HostInfo& self_;
  TraceRecorder& tracer_;
  GetPeerHostInfoFn get_peer_host_info_fn_;
  InvalidatePeerHostInfoFn invalidate_peer_host_info_fn_;

  // Registered once in `Start()` before background threads begin.
  OnChannelReadyFn on_channel_ready_;
  OnCloseChannelsFn on_close_channels_;
  OnPeerDeadFn on_peer_dead_;

  // Control-plane peer state and monotonic generation counter, accessed
  // exclusively on `control_thread_`.
  uint64_t next_epoch_ = 1;
  absl::flat_hash_map<PeerId, PeerConn> peer_conns_;

  // Stateless channel factory.
  std::unique_ptr<ChannelManager> channel_manager_;

  // Blocking host-info lookup queue and background thread.
  absl::Mutex lookup_mu_;
  bool lookup_stop_ ABSL_GUARDED_BY(lookup_mu_) = false;
  std::deque<LookupRequest> lookup_queue_ ABSL_GUARDED_BY(lookup_mu_);
  util::Jthread lookup_thread_;

  // Serialized connection lifecycle event queue and control thread.
  absl::Mutex control_mu_;
  bool control_stop_ ABSL_GUARDED_BY(control_mu_) = false;
  std::deque<ControlEvent> control_queue_ ABSL_GUARDED_BY(control_mu_);
  util::Jthread control_thread_;
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_CONNECTOR_H_
