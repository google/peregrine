#ifndef PEREGRINE_SRC_INTERNAL_ENGINE_TRANSFER_MANAGER_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE_TRANSFER_MANAGER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/inlined_vector.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine/active_post.h"
#include "peregrine/src/internal/engine/peer_connector.h"
#include "peregrine/src/internal/engine/peer_discovery.h"
#include "peregrine/src/internal/engine/peer_work_queue.h"
#include "peregrine/src/internal/engine/post_tracker.h"
#include "peregrine/src/internal/engine/worker.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal {

// Executes data-plane transfers across peers.
//
// Accepts submitted posts without blocking, delegates connection lifecycle and
// disconnect fate-sharing to `PeerConnector`, and drives chunk transmission
// and reception (including read replies) across per-rail worker threads.
//
// Thread-safety: This class is thread-safe.
class TransferManager final {
 public:
  // Creates and starts a transfer manager for the local host, populating its
  // data-plane listeners and spawning per-rail workers and connection control
  // threads. The host info, metrics, and tracer must outlive the manager.
  // Returns nullptr on failure.
  static std::unique_ptr<TransferManager> Create(
      const Config& config, HostInfo& self, EngineMetrics& metrics,
      TraceRecorder& tracer, GetPeerHostInfoFn get_peer_host_info_fn,
      RecvPostCallback recv_post_callback = nullptr,
      ResolveAddrCallback resolve_addr_callback = nullptr,
      InvalidatePeerHostInfoFn invalidate_peer_host_info_fn = nullptr);

  DISALLOW_COPY(TransferManager);
  DISALLOW_MOVE(TransferManager);

  // Stops the peer connector, then all workers, before destroying peer state.
  ~TransferManager();

  // Registers an initiator post on the target peer's tracker, returning the
  // active post with a caller TX pin ready for submission.
  absl::StatusOr<std::shared_ptr<ActivePost>> AddInitiator(
      const PeerId& peer, Handle handle, absl::Span<const Request> reqs,
      absl::Span<const RequestInfo> req_infos, ActivePost::OnDone on_complete,
      uint64_t start_mono_us, const TraceContext& trace_ctx);

  // Queues an outgoing initiator post for transfer without blocking, adopting
  // the caller's TX pin. Wakes active workers if channels are ready, or
  // requests asynchronous peer connection setup if idle.
  void Submit(std::shared_ptr<ActivePost> state, const Metadata& metadata,
              absl::Span<const RequestInfo> req_infos);

  // Cancels queued work matching a handle for a peer (optionally scoped by
  // role).
  void Cancel(const PeerId& peer, Handle handle,
              std::optional<bool> is_initiator = std::nullopt);

  // Returns the total number of workers owned by this manager.
  size_t NumWorkers() const { return workers_.size(); }

  // Returns the number of workers assigned to the given local rail (0 if none).
  size_t NumWorkersForRail(int32_t rail_id) const;

 private:
  // Hot-path outgoing queue, active-post tracker, and worker wake list for one
  // peer. Entries are never erased while alive so worker sessions hold stable
  // `PeerWorkQueue&` and `PostTracker&` references without locking.
  struct PeerState {
    PeerState(PeerId peer, EngineMetrics& metrics, TraceRecorder& tracer,
              const RecvPostCallback* recv_cb,
              const ResolveAddrCallback* resolve_cb,
              const size_t initial_wake = 0)
        : tracker(std::move(peer), metrics, tracer, recv_cb, resolve_cb),
          next_wake(initial_wake) {}

    // Declared before `work_queue` so queued posts drop before the peer's
    // tracker during shutdown.
    PostTracker tracker;
    PeerWorkQueue work_queue;

    absl::Mutex mu;
    // Active workers kept interleaved across rails so rotating wakes alternate
    // across NICs regardless of channel handshake arrival order.
    absl::InlinedVector<Worker*, 16> workers ABSL_GUARDED_BY(mu);
    // Starting index rotated on each post so small transfers spread across
    // rails and workers instead of starving behind the first-connected channel.
    size_t next_wake ABSL_GUARDED_BY(mu) = 0;
    // Avoids spamming connection requests during cold-start bursts.
    bool connect_requested ABSL_GUARDED_BY(mu) = false;
  };

 private:
  TransferManager(const HostInfo& self, EngineMetrics& metrics,
                  TraceRecorder& tracer, RecvPostCallback recv_cb,
                  ResolveAddrCallback resolve_cb,
                  std::unique_ptr<PeerConnector> peer_connector);

  // Spawns per-rail workers pinned to each rail's NUMA node. Returns false if
  // any worker fails to initialize.
  bool initWorkers();

  // Returns the hot-path state for a peer, creating it if needed.
  PeerState& getOrCreatePeerState(const PeerId& peer)
      ABSL_LOCKS_EXCLUDED(peer_states_mu_);

  // Returns the hot-path state for a peer, or nullptr if none exists.
  PeerState* findPeerState(const PeerId& peer)
      ABSL_LOCKS_EXCLUDED(peer_states_mu_);

  // Enqueues an outgoing post on a peer's hot-path queue and wakes active
  // workers (or requests cold-start setup if no channels are active).
  void enqueuePost(PeerState& state, const PeerId& peer,
                   std::shared_ptr<ActivePost> post);

  // Hands a ready channel from `PeerConnector` to a local rail worker,
  // publishes that worker on the peer's wake list, and records the handle for
  // teardown.
  ChannelId onChannelReady(const PeerId& peer, int32_t local_rail_id,
                           std::unique_ptr<Channel> ch);

  // Requests asynchronous closure of all active channels tracked for a peer.
  void onCloseChannels(const PeerId& peer);

  // Clears a peer's wake list, drains queued posts, and fails active posts
  // once `PeerConnector` confirms no old channels remain for the peer.
  void onPeerDead(const PeerId& peer);

  // Selects a worker on the requested local rail by minimizing the peer's
  // existing channels on that worker first and total active channels second,
  // falling back to any rail if none exist.
  Worker* pickWorker(const PeerId& peer, int32_t local_rail_id);

 private:
  // Immutable identity and non-owning engine services.
  const HostInfo& self_;
  EngineMetrics& metrics_;
  TraceRecorder& tracer_;
  // Declared before `peer_states_` so trackers and active posts never outlive
  // the receiver callbacks.
  const RecvPostCallback recv_cb_;
  const ResolveAddrCallback resolve_cb_;

  // Per-peer hot-path state; never erased while alive so worker sessions hold
  // stable `PeerWorkQueue&` and `PostTracker&` references.
  absl::Mutex peer_states_mu_;
  absl::flat_hash_map<PeerId, std::unique_ptr<PeerState>> peer_states_
      ABSL_GUARDED_BY(peer_states_mu_);

  // Active channel handles per peer and per-worker active channel counts
  // (indexed by worker ID), accessed exclusively on `PeerConnector`'s
  // serialized control callbacks (`onChannelReady` / `onCloseChannels` /
  // `onPeerDead`).
  absl::flat_hash_map<PeerId, std::vector<std::pair<ChannelId, Worker*>>>
      peer_channels_;
  std::vector<size_t> worker_load_;

  // Peer connection lifecycle coordinator (outlives workers on shutdown).
  std::unique_ptr<PeerConnector> peer_connector_;

  // Fixed worker pools after construction, so read without a lock.
  std::vector<std::unique_ptr<Worker>> workers_;
  absl::flat_hash_map<int32_t, std::vector<Worker*>> rail_workers_;
};

}  // namespace peregrine::internal

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE_TRANSFER_MANAGER_H_
