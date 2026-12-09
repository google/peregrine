#include "peregrine/src/internal/engine2/peer_state.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/container/inlined_vector.h"
#include "absl/log/check.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/engine2/assumptions.h"
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/worker.h"
#include "peregrine/src/internal/trace/trace_context.h"

namespace peregrine::internal::engine2 {

PeerState::PeerState(const PeerId peer, OnNeedSetupFn on_need_setup,
                     OnPeerDeadFn on_peer_dead)
    : peer_(peer),
      on_need_setup_(std::move(on_need_setup)),
      on_peer_dead_(std::move(on_peer_dead)) {}

void PeerState::Enqueue(std::shared_ptr<QueuedPost> post) {
  const Handle handle = post->state->handle();
  const TraceContext trace_ctx = post->state->trace_ctx();
  absl::InlinedVector<Worker*, 16> to_wake;
  bool need_setup = false;
  {
    absl::MutexLock lock(mu_);
    // Skip posts that were already failed by a concurrent peer disconnect
    // between registration and enqueue; `post` drops after `mu_` releases.
    if (ABSL_PREDICT_FALSE(!post->state->IsInProgress())) return;
    work_queue_.Enqueue(std::move(post));
    for (const WorkerEntry& entry : workers_) {
      to_wake.push_back(entry.worker);
    }
    if (!setup_in_flight_ && active_channels_ == 0 && pending_connects_ == 0) {
      setup_in_flight_ = true;
      need_setup = true;
      if (trace_ctx.is_traced) {
        setup_trace_ = SetupTrace{.handle = handle, .trace_ctx = trace_ctx};
      }
    }
  }
  // Safe outside the lock: the callback and workers are thread-safe, workers
  // outlive channels, and newly added channels schedule their own initial TX.
  if (need_setup) {
    if (on_need_setup_ != nullptr) {
      on_need_setup_(peer_, handle, trace_ctx);
    }
  } else {
    for (Worker* worker : to_wake) {
      worker->Wake(peer_);
    }
  }
}

bool PeerState::OnConnectsStarted(const int count) {
  DCHECK_GT(count, 0);
  absl::MutexLock lock(mu_);
  DCHECK(setup_in_flight_);
  DCHECK_EQ(pending_connects_, 0);
  setup_in_flight_ = false;
  if (active_channels_ > 0) return false;
  pending_connects_ += count;
  return true;
}

void PeerState::AbortSetup() {
  // Declared before the lock so post destructors run after unlocking.
  std::vector<std::shared_ptr<ActivePost>> to_drop;
  {
    absl::MutexLock lock(mu_);
    DCHECK(setup_in_flight_);
    setup_in_flight_ = false;
    to_drop = drainIfDeadLocked();
  }
}

std::optional<PeerState::SetupTrace> PeerState::OnChannelReady(
    Worker* worker, const bool is_outbound) {
  DCHECK(worker != nullptr);
  absl::MutexLock lock(mu_);
  if (is_outbound && pending_connects_ > 0) --pending_connects_;
  ++active_channels_;
  const auto it = std::find_if(
      workers_.begin(), workers_.end(),
      [worker](const WorkerEntry& entry) { return entry.worker == worker; });
  if (it == workers_.end()) {
    workers_.push_back(WorkerEntry{.worker = worker, .count = 1});
  } else {
    ++it->count;
  }
  return std::exchange(setup_trace_, std::nullopt);
}

void PeerState::OnConnectFailed() {
  // Declared before the lock so post destructors run after unlocking.
  std::vector<std::shared_ptr<ActivePost>> to_drop;
  {
    absl::MutexLock lock(mu_);
    if (pending_connects_ > 0) --pending_connects_;
    to_drop = drainIfDeadLocked();
  }
}

void PeerState::OnChannelClosed(Worker* worker) {
  DCHECK(worker != nullptr);
  // Declared before the lock so post destructors run after unlocking.
  std::vector<std::shared_ptr<ActivePost>> to_drop;
  {
    absl::MutexLock lock(mu_);
    const auto it = std::find_if(
        workers_.begin(), workers_.end(),
        [worker](const WorkerEntry& entry) { return entry.worker == worker; });
    if (it == workers_.end()) {
      DCHECK(false) << "closing untracked worker channel";
      return;
    }
    if (--it->count == 0) {
      workers_.erase(it);
    }
    DCHECK_GT(active_channels_, 0);
    if (active_channels_ > 0) --active_channels_;
    to_drop = drainIfDeadLocked();
  }
}

void PeerState::Purge(const Handle handle,
                      const std::optional<bool> is_initiator) {
  work_queue_.Purge(handle, is_initiator);
}

std::vector<std::shared_ptr<ActivePost>> PeerState::drainIfDeadLocked() {
  static_assert(assumptions::kSetupFailuresAbortQueuedPosts);
  if (active_channels_ > 0 || setup_in_flight_ || pending_connects_ > 0) {
    return {};
  }
  DCHECK(workers_.empty());
  setup_trace_.reset();
  std::vector<std::shared_ptr<ActivePost>> to_drop = work_queue_.Drain();
  if (on_peer_dead_ != nullptr) {
    std::vector<std::shared_ptr<ActivePost>> evicted = on_peer_dead_(peer_);
    to_drop.insert(to_drop.end(), std::make_move_iterator(evicted.begin()),
                   std::make_move_iterator(evicted.end()));
  }
  return to_drop;
}

}  // namespace peregrine::internal::engine2
