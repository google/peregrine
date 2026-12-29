#ifndef PEREGRINE_SRC_INTERNAL_ENGINE_POST_TRACKER_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE_POST_TRACKER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine/active_post.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal {

// Tracks active posts for a single remote peer, partitioned by transfer role
// (initiator vs. responder):
//   - Initiator posts (locally enqueued writes and reads) are keyed by handle.
//   - Responder posts (peer-initiated writes and reads) live in a separate
//     handle map so remote handles never collide with or shadow local handles.
//
// Invariants:
// - `std::shared_ptr<ActivePost>` acts as the buffer pin: completion/failure is
//   delivered from `~ActivePost()` once the tracker has evicted the post and
//   every TX/RX worker has dropped its reference.
// - No post is evicted from `initiator_posts_` or `responder_posts_` while
//   still in progress.
// - Initiator and responder table locks are never nested; per-chunk updates run
//   inside `ActivePost` outside table locks; completion callbacks
//   (`on_complete`, `recv_cb`) always run with no locks held (`resolve_cb` runs
//   under `responder_mu_` to deduplicate concurrent `PostInfo` frames and must
//   not re-enter `PostTracker`).
//
// Thread-safety: This class is thread-safe.
class PostTracker final {
 public:
  enum class ResponderStatus : uint8_t {
    kUnknown = 0,  // Not registered and not recorded as failed.
    kRegistered,   // Active responder post exists for the handle.
    kFailed,       // Previously failed responder registration.
  };

  // Outcome of attempting to claim an incoming chunk for receiving.
  struct AcquireRxResult {
    ChunkState state = ChunkState::kInvalid;
    // Set iff the chunk was newly claimed (`state == ChunkState::kEmpty`).
    // Holding `post` defers completion until CompleteRxChunk() or
    // AbortRxChunk() drops it.
    std::shared_ptr<ActivePost> post;
    Byte* dst = nullptr;
  };

 public:
  // Creates a post tracker bound to one remote peer. The metrics, tracer, and
  // any non-null receiver callbacks are non-owning and must outlive this
  // tracker and every active post it creates.
  PostTracker(PeerId peer, EngineMetrics& metrics, TraceRecorder& tracer,
              const RecvPostCallback* recv_cb = nullptr,
              const ResolveAddrCallback* resolve_cb = nullptr);

  DISALLOW_COPY(PostTracker);
  DISALLOW_MOVE(PostTracker);

  ~PostTracker() = default;

  // Returns the remote peer whose active posts are tracked by this instance.
  const PeerId& peer() const { return peer_; }

  // Registers an initiator post for this peer (op inferred from the first
  // request). Holding the returned `shared_ptr` defers completion/failure
  // delivery until TX finishes. Returns `AlreadyExists` if the handle is
  // already active for this peer.
  absl::StatusOr<std::shared_ptr<ActivePost>> AddInitiator(
      Handle handle, absl::Span<const Request> reqs,
      absl::Span<const RequestInfo> req_infos, ActivePost::OnDone on_complete,
      uint64_t start_mono_us, const TraceContext& trace_ctx)
      ABSL_LOCKS_EXCLUDED(initiator_mu_);

  // Returns whether a handle already has a registered or failed responder entry
  // for this peer, allowing duplicate `PostInfo` frames on sibling channels to
  // skip payload allocation, deserialization, and validation.
  ResponderStatus LookupResponder(Handle handle) const
      ABSL_LOCKS_EXCLUDED(responder_mu_);

  // Validates and registers a responder post from an incoming `PostInfo` frame.
  // Returns the newly created post on success (holding the returned pointer
  // defers completion until dropped), `AlreadyExists` if already registered, or
  // another error on validation/resolution failure (notifying the receive
  // callback once outside locks on resolution failure).
  absl::StatusOr<std::shared_ptr<ActivePost>> AddResponder(
      Handle handle, absl::Span<const RequestInfo> reqs,
      const Metadata& metadata, uint64_t start_us)
      ABSL_LOCKS_EXCLUDED(responder_mu_);

  // Claims an incoming chunk and destination buffer for a data header, routing
  // directly by opcode (`kReadData` -> initiator read; `kData` -> responder
  // write).
  AcquireRxResult AcquireRxChunk(const DataHeader& chunk)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

  // Marks a previously claimed incoming chunk as received, records latency and
  // evicts the post if it was the last chunk, and releases the caller's pin.
  void CompleteRxChunk(const DataHeader& chunk,
                       std::shared_ptr<ActivePost> post)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

  // Releases a previously claimed incoming chunk back to unreceived after a
  // receive abort and drops the caller's pin.
  void AbortRxChunk(const DataHeader& chunk, std::shared_ptr<ActivePost> post);

  // Records an incoming TX chunk ACK, routing directly by opcode (`kReadData`
  // -> responder read; `kData` -> initiator write), and handles tracing,
  // latency, eviction, and callbacks.
  bool AckTxChunk(const DataHeader& chunk, int worker_id)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

  // Fails an active post in the initiator or responder table for this peer.
  bool Fail(Handle handle, bool is_initiator)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

  // Evicts and marks failed every active initiator and responder post,
  // recording initiator error metrics and clearing responder failure dedup
  // entries. Returns the evicted posts so callers holding outer locks can drop
  // them after releasing those locks.
  std::vector<std::shared_ptr<ActivePost>> FailAll()
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

 private:
  // Bounded FIFO cache of handles for failed posts, used to ignore duplicate
  // post requests instead of treating them as new entries.
  class FailedResponderCache {
   public:
    bool Contains(Handle handle) const;
    void Insert(Handle handle);
    void Clear();

   private:
    absl::flat_hash_set<Handle> handles_;
    std::vector<Handle> ring_;
    size_t next_ = 0;
  };

  bool hasRecvCb() const { return recv_cb_ != nullptr && *recv_cb_ != nullptr; }
  bool hasResolveCb() const {
    return resolve_cb_ != nullptr && *resolve_cb_ != nullptr;
  }
  std::optional<std::vector<Byte*>> resolveResponderBuffers(
      const Metadata& metadata, absl::Span<const RequestInfo> reqs) const;
  std::shared_ptr<ActivePost> findInitiator(Handle handle, Op op)
      ABSL_LOCKS_EXCLUDED(initiator_mu_);
  std::shared_ptr<ActivePost> findResponder(Handle handle, Op op)
      ABSL_LOCKS_EXCLUDED(responder_mu_);
  // Evicts the post from its role table if the slot still references it.
  void evictIfMatch(const std::shared_ptr<ActivePost>& post)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

 private:
  const PeerId peer_;
  // Non-owning engine sinks and callbacks (must outlive this tracker).
  EngineMetrics& metrics_;
  TraceRecorder& tracer_;
  const RecvPostCallback* const recv_cb_;
  const ResolveAddrCallback* const resolve_cb_;

  // Active locally initiated posts for this peer, keyed by handle.
  mutable absl::Mutex initiator_mu_;
  absl::flat_hash_map<Handle, std::shared_ptr<ActivePost>> initiator_posts_
      ABSL_GUARDED_BY(initiator_mu_);

  // Peer-initiated posts for this peer, keyed by handle.
  mutable absl::Mutex responder_mu_;
  absl::flat_hash_map<Handle, std::shared_ptr<ActivePost>> responder_posts_
      ABSL_GUARDED_BY(responder_mu_);
  FailedResponderCache failed_responders_ ABSL_GUARDED_BY(responder_mu_);
};

}  // namespace peregrine::internal

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE_POST_TRACKER_H_
