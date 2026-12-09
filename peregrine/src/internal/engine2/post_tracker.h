#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_POST_TRACKER_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_POST_TRACKER_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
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
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal::engine2 {

// Tracks active posts for an engine, partitioned by transfer role (initiator
// vs. responder):
//   - Initiator posts (locally enqueued writes and reads) are keyed by handle.
//   - Responder posts (peer-initiated writes and reads) are keyed by
//     (peer, handle) so peers cannot collide or shadow local handles.
//
// Invariants:
// - `std::shared_ptr<ActivePost>` acts as the buffer pin: completion/failure is
//   delivered from `~ActivePost()` once the tracker has evicted the post and
//   every TX/RX worker has dropped its reference.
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
    kRegistered,   // Active responder post exists for `(peer, handle)`.
    kFailed,       // Previously failed responder registration.
  };

  // Resolved write-reply descriptors and post state returned when a remote read
  // is registered. Holding `state` keeps the responder callback deferred until
  // TX finishes.
  struct ReadReply {
    std::shared_ptr<ActivePost> state;
    std::vector<Request> reqs;
    std::vector<RequestInfo> req_infos;
  };

  // Result of registering a responder post from an incoming `PostInfo` frame.
  struct ResponderResult {
    bool accepted = false;
    // Set iff a new remote read was registered (empty for writes and
    // duplicates).
    std::optional<ReadReply> read_reply;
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
  PostTracker(EngineMetrics& metrics, TraceRecorder& tracer,
              RecvPostCallback recv_cb = nullptr,
              ResolveAddrCallback resolve_cb = nullptr);

  DISALLOW_COPY(PostTracker);
  DISALLOW_MOVE(PostTracker);

  ~PostTracker() = default;

  // Registers an initiator post under `handle` bound to `peer` (op inferred
  // from the first request). Holding the returned `shared_ptr` defers
  // completion/failure delivery until TX finishes. Returns `AlreadyExists` if
  // `handle` is already active.
  absl::StatusOr<std::shared_ptr<ActivePost>> AddInitiator(
      Handle handle, const PeerId& peer, absl::Span<const Request> reqs,
      absl::Span<const RequestInfo> req_infos, ActivePost::OnDone on_complete,
      uint64_t start_mono_us, const TraceContext& trace_ctx)
      ABSL_LOCKS_EXCLUDED(initiator_mu_);

  // Returns whether `(peer, handle)` already has a registered or failed
  // responder entry, allowing duplicate `PostInfo` frames on sibling channels
  // to skip payload allocation, deserialization, and validation.
  ResponderStatus LookupResponder(const PeerId& peer, Handle handle) const
      ABSL_LOCKS_EXCLUDED(responder_mu_);

  // Validates and registers a responder post from an incoming PostInfo frame
  // (idempotent across channels). Resolves buffers and, on failure, notifies
  // the receive callback once outside locks and returns `accepted = false` so
  // the caller sends a failure header. Remote reads return a `ReadReply`
  // carrying `state` to keep completion deferred until TX finishes.
  ResponderResult AddResponder(const PeerId& peer, Handle handle,
                               absl::Span<const RequestInfo> reqs,
                               const Metadata& metadata, uint64_t start_us)
      ABSL_LOCKS_EXCLUDED(responder_mu_);

  // Claims an incoming chunk and destination buffer for a data header, routing
  // directly by opcode (`kReadData` -> initiator read; `kData` -> responder
  // write).
  AcquireRxResult AcquireRxChunk(const PeerId& peer, const DataHeader& chunk)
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
  // -> responder read; `kData` -> peer-bound initiator write), and handles
  // tracing, latency, eviction, and callbacks.
  bool AckTxChunk(const PeerId& peer, const DataHeader& chunk, int worker_id)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

  // Fails a post in the initiator table (`is_initiator == true`, verifying peer
  // binding) or the responder table (`is_initiator == false`).
  bool Fail(const PeerId& peer, Handle handle, bool is_initiator)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

 private:
  using ResponderKey = std::pair<PeerId, Handle>;

 private:
  std::optional<std::vector<Byte*>> resolveResponderBuffers(
      const Metadata& metadata, absl::Span<const RequestInfo> reqs) const;
  std::shared_ptr<ActivePost> findInitiator(const PeerId& peer, Handle handle,
                                            Op op)
      ABSL_LOCKS_EXCLUDED(initiator_mu_);
  std::shared_ptr<ActivePost> findResponder(const PeerId& peer, Handle handle,
                                            Op op)
      ABSL_LOCKS_EXCLUDED(responder_mu_);
  // Evicts `post` from its role table if the slot still references `post`.
  void evictIfMatch(const std::shared_ptr<ActivePost>& post)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

 private:
  // Non-owning engine sinks and callbacks (must outlive the tracker).
  EngineMetrics& metrics_;
  TraceRecorder& tracer_;
  const RecvPostCallback recv_cb_;
  const ResolveAddrCallback resolve_cb_;

  // Active locally initiated posts keyed by handle.
  mutable absl::Mutex initiator_mu_;
  absl::flat_hash_map<Handle, std::shared_ptr<ActivePost>> initiator_posts_
      ABSL_GUARDED_BY(initiator_mu_);

  // Peer-initiated posts keyed by (peer, handle).
  mutable absl::Mutex responder_mu_;
  absl::flat_hash_map<ResponderKey, std::shared_ptr<ActivePost>>
      responder_posts_ ABSL_GUARDED_BY(responder_mu_);
  // Bounded set deduplicating concurrent PostInfo frames after resolve failure.
  absl::flat_hash_set<ResponderKey> failed_responders_
      ABSL_GUARDED_BY(responder_mu_);
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_POST_TRACKER_H_
