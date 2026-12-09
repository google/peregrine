#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_TRANSFER_MANAGER_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_TRANSFER_MANAGER_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/engine2/channel_manager.h"
#include "peregrine/src/internal/engine2/peer_discovery.h"
#include "peregrine/src/internal/engine2/peer_state.h"
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/post_tracker.h"
#include "peregrine/src/internal/engine2/worker.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/macro.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::internal::engine2 {

// Executes data-plane transfers across peers.
//
// Accepts submitted posts without blocking, lazily establishes and accepts
// peer connections across local NIC rails, and drives chunk transmission and
// reception (including read replies) to completion or failure.
//
// Thread-safety: This class is thread-safe.
class TransferManager final {
 public:
  // Creates and starts a transfer manager for the local host, populating
  // `self.data_plane_listeners` and spawning per-rail workers to accept
  // connections and drive peer setup. `self`, `tracker`, `metrics`, and
  // `tracer` must outlive the manager. Returns nullptr on failure.
  static std::unique_ptr<TransferManager> Create(
      const Config& config, HostInfo& self, PostTracker& tracker,
      EngineMetrics& metrics, TraceRecorder& tracer,
      GetPeerHostInfoFn get_peer_host_info_fn);

  DISALLOW_COPY(TransferManager);
  DISALLOW_MOVE(TransferManager);

  // Stops the setup thread, then the channel manager, then workers and peers.
  ~TransferManager();

  // Queues an outgoing initiator post (with pre-built request descriptors and
  // pre-pinned tracked state) for transfer without blocking. Adopts ownership
  // of the caller's TX pin on `state`. Wakes active workers if channels are
  // ready, and triggers asynchronous peer setup if needed.
  void Submit(const PeerId& peer, Post post, std::vector<RequestInfo> req_infos,
              std::shared_ptr<ActivePost> state);

  // Cancels queued work for a handle to a peer (optionally scoped by role).
  void Cancel(const PeerId& peer, Handle handle,
              std::optional<bool> is_initiator = std::nullopt);

  // Returns the total number of workers owned by this manager.
  size_t NumWorkers() const { return workers_.size(); }

  // Returns the number of workers assigned to `rail_id` (0 if none).
  size_t NumWorkersForRail(int32_t rail_id) const;

 private:
  // Queued cold-start setup request along with the triggering post's trace.
  struct SetupRequest {
    PeerId peer;
    Handle handle = kInvalidHandle;
    TraceContext trace_ctx;
  };

  // Workers assigned to a single local rail, with a round-robin cursor.
  struct RailWorkers {
    std::vector<Worker*> workers;
    std::atomic<size_t> next = 0;
  };

 private:
  TransferManager(const Config& config, const HostInfo& self,
                  PostTracker& tracker, EngineMetrics& metrics,
                  TraceRecorder& tracer,
                  GetPeerHostInfoFn get_peer_host_info_fn,
                  std::unique_ptr<ChannelManager> channel_manager);

  // Returns the state of a peer, creating it if needed.
  PeerState& getOrCreatePeer(const PeerId& peer) ABSL_LOCKS_EXCLUDED(peers_mu_);

  // Returns the state of a peer, or nullptr if none exists.
  PeerState* findPeer(const PeerId& peer) ABSL_LOCKS_EXCLUDED(peers_mu_);

  // Background loop resolving host info and initiating async connects.
  void setupLoop();

  // Performs a blocking host info lookup and starts async connects for one
  // peer on the setup thread.
  void setupPeer(const SetupRequest& req);

  // Marks the peer ready, creates a channel session, and hands it to a worker
  // on the local rail with per-channel close cleanup.
  void onChannelReady(const PeerId& peer, int32_t local_rail_id,
                      int32_t remote_rail_id, bool is_outbound,
                      std::unique_ptr<Channel> ch);

  // Records a connect failure and fails queued posts if no active or in-flight
  // paths remain.
  void onConnectFailed(const PeerId& peer, int32_t local_rail_id,
                       int32_t remote_rail_id, absl::Status status);

  // Enqueues a data-only reply for a remote read directly on the peer's state.
  void submitReadReply(PeerState& peer_state, PostTracker::ReadReply reply);

  // Marks every drained post failed in the tracker and releases its pin.
  void failPosts(std::vector<std::shared_ptr<QueuedPost>> posts);

  // Picks the next worker for a local rail (round-robin), falling back to any
  // worker if that rail has none.
  Worker* pickWorker(int32_t local_rail_id);

 private:
  // Immutable configuration and non-owning engine services.
  const Config config_;
  const HostInfo& self_;
  PostTracker& tracker_;
  EngineMetrics& metrics_;
  TraceRecorder& tracer_;
  GetPeerHostInfoFn get_peer_host_info_fn_;

  // Per-peer state. Entries are never erased while alive, so references stay
  // valid without holding the map lock.
  absl::Mutex peers_mu_;
  absl::flat_hash_map<PeerId, std::unique_ptr<PeerState>> peers_
      ABSL_GUARDED_BY(peers_mu_);

  // Fixed worker pools after construction, so read without a lock.
  std::vector<std::unique_ptr<Worker>> workers_;
  absl::flat_hash_map<int32_t, std::unique_ptr<RailWorkers>> rail_workers_;

  // Stateless channel factory.
  std::unique_ptr<ChannelManager> channel_manager_;

  // Asynchronous cold-start peer setup queue and background thread.
  absl::Mutex setup_mu_;
  bool setup_stop_ ABSL_GUARDED_BY(setup_mu_) = false;
  std::deque<SetupRequest> setup_queue_ ABSL_GUARDED_BY(setup_mu_);
  const absl::AnyInvocable<void(const PeerId&, Handle, const TraceContext&)
                               const>
      schedule_setup_;
  util::Jthread setup_thread_;
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_TRANSFER_MANAGER_H_
