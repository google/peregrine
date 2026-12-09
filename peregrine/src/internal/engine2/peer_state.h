#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_STATE_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_STATE_H_

#include <memory>
#include <optional>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/inlined_vector.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/worker.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal::engine2 {

// Per-peer connection setup state, assigned workers, and outgoing work queue.
//
// Thread-safety: This class is thread-safe.
class PeerState final {
 public:
  // Trace metadata of the post that triggered cold-start peer setup.
  struct SetupTrace {
    Handle handle = kInvalidHandle;
    TraceContext trace_ctx;
  };

  // Invoked outside the peer state lock when a queued post triggers cold-start
  // peer setup. Must be thread-safe and outlive `PeerState`.
  using OnNeedSetupFn = absl::AnyInvocable<void(const PeerId&, Handle,
                                                const TraceContext&) const>;

  // Invoked under the peer state lock when the peer transitions to dead (no
  // active channels, setups, or pending connects remain) to evict and mark
  // failed all active posts for the peer. Returned posts are dropped after the
  // lock releases so `~ActivePost()` callbacks always run unlocked. Must be
  // thread-safe and outlive `PeerState`.
  using OnPeerDeadFn =
      absl::AnyInvocable<std::vector<std::shared_ptr<ActivePost>>(const PeerId&)
                             const>;

 public:
  explicit PeerState(PeerId peer, OnNeedSetupFn on_need_setup = nullptr,
                     OnPeerDeadFn on_peer_dead = nullptr);

  DISALLOW_COPY(PeerState);
  DISALLOW_MOVE(PeerState);

  ~PeerState() = default;

  // Returns the peer's outgoing work queue. Safe to pass to channel sessions as
  // long as this peer state outlives them.
  PeerWorkQueue& work_queue() { return work_queue_; }

  // Queues an outgoing post, then (outside the lock) wakes active workers
  // serving this peer or triggers cold-start peer setup if no channels, setups,
  // or connects are active. Drops posts that already reached a terminal state
  // without enqueuing or triggering setup.
  void Enqueue(std::shared_ptr<QueuedPost> post) ABSL_LOCKS_EXCLUDED(mu_);

  // Finishes the in-flight setup phase and reserves outbound connects to start.
  // Returns false without starting connects if an active channel arrived during
  // setup.
  bool OnConnectsStarted(int count) ABSL_LOCKS_EXCLUDED(mu_);

  // Finishes a failed setup attempt, draining queued posts and failing all
  // active posts for the peer if no active or pending paths remain.
  void AbortSetup() ABSL_LOCKS_EXCLUDED(mu_);

  // Records a ready channel on a worker (outbound or inbound). Returns the
  // active setup trace once if a traced cold-start setup was in progress.
  std::optional<SetupTrace> OnChannelReady(Worker* worker,
                                           bool is_outbound = false)
      ABSL_LOCKS_EXCLUDED(mu_);

  // Records one failed outbound connect, draining queued posts and failing all
  // active posts for the peer if no active channels, setups, or connects
  // remain.
  void OnConnectFailed() ABSL_LOCKS_EXCLUDED(mu_);

  // Records a closed channel on a worker. Removes the worker once it no longer
  // serves any channel to this peer, and drains queued posts and fails all
  // active posts for the peer if no active channels, setups, or connects
  // remain.
  void OnChannelClosed(Worker* worker) ABSL_LOCKS_EXCLUDED(mu_);

  // Drops queued posts matching the handle (and role when specified).
  // Already-claimed chunks are not affected.
  void Purge(Handle handle, std::optional<bool> is_initiator = std::nullopt);

 private:
  // Tracks how many active channels to this peer are assigned to a worker.
  struct WorkerEntry {
    Worker* worker = nullptr;
    int count = 0;
  };

 private:
  // If no active channels, in-flight setups, or outbound connects remain,
  // clears setup trace, drains queued posts, and fails all active posts,
  // returning them so destructors run after the lock releases.
  std::vector<std::shared_ptr<ActivePost>> drainIfDeadLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

 private:
  const PeerId peer_;
  const OnNeedSetupFn on_need_setup_;
  const OnPeerDeadFn on_peer_dead_;

  // Outgoing chunk queue (internally synchronized).
  PeerWorkQueue work_queue_;

  // Per-peer connection accounting and active worker wake list.
  mutable absl::Mutex mu_;
  bool setup_in_flight_ ABSL_GUARDED_BY(mu_) = false;
  int pending_connects_ ABSL_GUARDED_BY(mu_) = 0;
  int active_channels_ ABSL_GUARDED_BY(mu_) = 0;
  std::optional<SetupTrace> setup_trace_ ABSL_GUARDED_BY(mu_);
  absl::InlinedVector<WorkerEntry, 16> workers_ ABSL_GUARDED_BY(mu_);
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_STATE_H_
