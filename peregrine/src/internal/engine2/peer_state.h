#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_STATE_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_STATE_H_

#include <memory>
#include <optional>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/inlined_vector.h"
#include "absl/functional/function_ref.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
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
  // peer setup.
  using OnNeedSetupFn =
      absl::FunctionRef<void(const PeerId&, Handle, const TraceContext&)>;

  explicit PeerState(PeerId peer);

  DISALLOW_COPY(PeerState);
  DISALLOW_MOVE(PeerState);

  ~PeerState() = default;

  // Returns the peer's outgoing work queue. Safe to pass to channel sessions as
  // long as this peer state outlives them.
  PeerWorkQueue& work_queue() { return work_queue_; }

  // Queues an outgoing post, then (outside the lock) wakes active workers
  // serving this peer or invokes the setup callback if no channels, setups, or
  // connects are active.
  void Enqueue(std::shared_ptr<QueuedPost> post, OnNeedSetupFn on_need_setup)
      ABSL_LOCKS_EXCLUDED(mu_);

  // Finishes the in-flight setup phase and reserves outbound connects to start.
  // Returns false without starting connects if an active channel arrived during
  // setup.
  bool OnConnectsStarted(int count) ABSL_LOCKS_EXCLUDED(mu_);

  // Finishes a failed setup attempt. Drains and returns queued posts to fail if
  // no active or pending paths remain.
  std::vector<std::shared_ptr<QueuedPost>> AbortSetup()
      ABSL_LOCKS_EXCLUDED(mu_);

  // Records a ready channel on a worker (outbound or inbound). Returns the
  // active setup trace once if a traced cold-start setup was in progress.
  std::optional<SetupTrace> OnChannelReady(Worker* worker,
                                           bool is_outbound = false)
      ABSL_LOCKS_EXCLUDED(mu_);

  // Records one failed outbound connect. Drains and returns queued posts to
  // fail if no active channels, setups, or connects remain.
  std::vector<std::shared_ptr<QueuedPost>> OnConnectFailed()
      ABSL_LOCKS_EXCLUDED(mu_);

  // Records a closed channel on a worker. Removes the worker once it no longer
  // serves any channel to this peer, and drains queued posts if no active
  // channels, setups, or connects remain.
  std::vector<std::shared_ptr<QueuedPost>> OnChannelClosed(Worker* worker)
      ABSL_LOCKS_EXCLUDED(mu_);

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
  // Clears setup trace and drains queued posts iff no active channels,
  // in-flight setups, or outbound connects remain.
  std::vector<std::shared_ptr<QueuedPost>> drainIfDeadLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

 private:
  const PeerId peer_;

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
