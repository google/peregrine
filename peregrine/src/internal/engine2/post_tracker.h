#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_POST_TRACKER_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_POST_TRACKER_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal::engine2 {

// Tracks active posts for an engine, partitioned by transfer role (initiator
// vs. responder) rather than byte direction:
//   - Initiator posts (locally enqueued writes and reads) are keyed by handle.
//   - Responder posts (peer-initiated writes and reads) are keyed by
//     (peer, handle) so peers cannot collide or shadow local handles.
//
// Invariants:
// - `std::shared_ptr<PostState>` acts as the buffer pin: completion/failure is
//   delivered from `~PostState()` once the tracker has evicted the post and
//   every TX/RX worker has dropped its reference.
// - Initiator, responder, and poll table locks are never nested; per-chunk
//   updates run under per-post locks outside table locks; completion callbacks
//   (`on_complete`, `recv_cb`) always run with no locks held (`resolve_cb` runs
//   under `responder_mu_` to deduplicate concurrent `PostInfo` frames and must
//   not re-enter `PostTracker`).
//
// Thread-safety: This class is thread-safe.
class PostTracker final {
 public:
  enum class ChunkState : uint8_t {
    kEmpty = 0,  // Not yet received or acknowledged.
    kBusy,       // Acquired by an RX worker mid-receive.
    kDone,       // Fully received or acknowledged.
    kInvalid,    // Missing request, out-of-bounds, or post already terminal.
  };

  enum class ResponderStatus : uint8_t {
    kUnknown = 0,  // Not registered and not recorded as failed.
    kRegistered,   // Active responder post exists for `(peer, handle)`.
    kFailed,       // Previously failed responder registration.
  };

  using OnDone = absl::AnyInvocable<void(Status)>;

  // Per-post state shared between the tracker, queued TX posts, and active RX
  // reads. Dropping the last `shared_ptr<PostState>` after the post reaches a
  // terminal state delivers `on_done` outside all tracker locks.
  struct PostState {
    // Per-request buffer bounds and chunk progress.
    struct Req {
      Byte* buf = nullptr;  // RX target base address (null for TX-only ops).
      uint64_t total_len = 0;
      uint32_t remaining = 0;  // Chunks not yet complete.
      std::vector<ChunkState> chunks;
    };

    ~PostState();

    // Immutable metadata set once at creation.
    Handle handle = kInvalidHandle;
    PeerId peer;
    Op op = Op::kWrite;
    bool is_initiator = false;
    uint64_t start_mono_us = 0;
    TraceContext trace_ctx;
    // Set for callback-driven initiator writes to record kCallbackDone.
    TraceRecorder* callback_tracer = nullptr;

    // Mutable per-post progress (never held across callbacks or table locks).
    mutable absl::Mutex mu;
    absl::flat_hash_map<ReqId, Req> reqs ABSL_GUARDED_BY(mu);
    uint32_t remaining_chunks ABSL_GUARDED_BY(mu) = 0;
    Status terminal_status ABSL_GUARDED_BY(mu) = Status::kInProgress;
    int completion_worker_id ABSL_GUARDED_BY(mu) = 0;
    OnDone on_done ABSL_GUARDED_BY(mu);  // Invoked once from ~PostState().
  };

  // Resolved write-reply descriptors and post state returned when a remote read
  // is registered. Holding `state` keeps the responder callback deferred until
  // TX finishes.
  struct ReadReply {
    std::shared_ptr<PostState> state;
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

  PostTracker(EngineMetrics& metrics, TraceRecorder& tracer,
              RecvPostCallback recv_cb = nullptr,
              ResolveAddrCallback resolve_cb = nullptr);

  DISALLOW_COPY(PostTracker);
  DISALLOW_MOVE(PostTracker);

  ~PostTracker() = default;

  // Allocates a unique handle and registers an initiator post bound to `peer`
  // (op inferred from the first request). Holding the returned `shared_ptr`
  // defers completion/failure delivery until TX finishes.
  absl::StatusOr<std::shared_ptr<PostState>> AddInitiator(
      const PeerId& peer, absl::Span<const Request> reqs,
      absl::Span<const RequestInfo> req_infos, OnDone on_complete,
      uint64_t start_mono_us, const TraceContext& trace_ctx)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, poll_mu_);

  // Queries a polled initiator post and reaps its entry once terminal and all
  // TX/RX references have dropped. Returns NotFound for callback-driven or
  // unknown handles.
  absl::StatusOr<Status> Poll(Handle handle) ABSL_LOCKS_EXCLUDED(poll_mu_);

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

  // Acquires an RX chunk slot and destination buffer for an incoming data
  // header (responder write first, then peer-bound initiator read). Holding
  // `*post_out` keeps completion deferred until ReleaseRxChunk() drops it.
  //
  // Wire v1 limitation: without a direction bit on DataHeader, a simultaneous
  // write and read reply from the same peer with the same handle prefers the
  // responder write.
  // TODO: Add a read-reply bit in DataHeader padding to route directly to one
  // table without a fallback lookup, and consider a per-session weak_ptr cache
  // to avoid map lookups on consecutive chunks.
  ChunkState AcquireRxChunk(const PeerId& peer, const DataHeader& chunk,
                            std::shared_ptr<PostState>* post_out,
                            Byte** dst_out)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

  // Releases an acquired RX chunk (marks done on success or rolls back to empty
  // on abort), handles latency and eviction, and drops the RX reference
  // outside locks so terminal completion fires if it was the last reference.
  void ReleaseRxChunk(const DataHeader& chunk, std::shared_ptr<PostState> post,
                      bool success)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

  // Records an incoming TX chunk ACK (peer-bound initiator write first, falling
  // back to responder read if absent, terminal, or unmatched) and handles
  // tracing, latency, eviction, and callbacks.
  //
  // Wire v1 limitation: without a direction bit on DataHeader, a simultaneous
  // active write and read reply to the same peer sharing both handle and
  // request ID prefers the initiator write.
  // TODO: Add a read-reply bit in DataHeader padding to route ACKs directly to
  // one table without a fallback lookup.
  bool AckTxChunk(const PeerId& peer, const DataHeader& chunk, int worker_id)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

  // Fails a post in the initiator table (`is_initiator == true`, verifying peer
  // binding) or the responder table (`is_initiator == false`).
  bool Fail(const PeerId& peer, Handle handle, bool is_initiator)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

 private:
  using ResponderKey = std::pair<PeerId, Handle>;

  // Lightweight status entry for polled initiator posts, kept outside
  // `initiator_posts_` so Poll() never contends with data-path workers.
  struct PollEntry {
    Status status = Status::kInProgress;
    TraceContext trace_ctx;
  };

 private:
  bool addResponderWriteLocked(PostState& post, const Metadata& metadata,
                               absl::Span<const RequestInfo> reqs)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(post.mu);
  bool addResponderReadLocked(PostState& post, const Metadata& metadata,
                              absl::Span<const RequestInfo> reqs,
                              ReadReply& reply)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(post.mu);
  void recordPolledCompletion(Handle handle, Status status)
      ABSL_LOCKS_EXCLUDED(poll_mu_);
  std::shared_ptr<PostState> findInitiator(const PeerId& peer, Handle handle,
                                           Op op)
      ABSL_LOCKS_EXCLUDED(initiator_mu_);
  std::shared_ptr<PostState> findResponder(const PeerId& peer, Handle handle,
                                           Op op)
      ABSL_LOCKS_EXCLUDED(responder_mu_);
  // Evicts `post` from its role table if the slot still references `post`.
  void evictIfMatch(const std::shared_ptr<PostState>& post)
      ABSL_LOCKS_EXCLUDED(initiator_mu_, responder_mu_);

 private:
  // Non-owning engine sinks and callbacks (must outlive the tracker).
  EngineMetrics& metrics_;
  TraceRecorder& tracer_;
  const RecvPostCallback recv_cb_;
  const ResolveAddrCallback resolve_cb_;

  std::atomic<Handle::ValueType> next_handle_;

  // Polled initiator post statuses keyed by handle, reaped by Poll(). Declared
  // before `initiator_posts_` so `polled_posts_` outlives queued PostStates
  // during ~PostTracker().
  mutable absl::Mutex poll_mu_;
  absl::flat_hash_map<Handle, PollEntry> polled_posts_
      ABSL_GUARDED_BY(poll_mu_);

  // Active locally initiated posts keyed by handle.
  // TODO: Shard by handle if lock contention appears in benchmarks.
  mutable absl::Mutex initiator_mu_;
  absl::flat_hash_map<Handle, std::shared_ptr<PostState>> initiator_posts_
      ABSL_GUARDED_BY(initiator_mu_);

  // Peer-initiated posts keyed by (peer, handle).
  // TODO: Partition per peer if lock contention appears in benchmarks.
  mutable absl::Mutex responder_mu_;
  absl::flat_hash_map<ResponderKey, std::shared_ptr<PostState>> responder_posts_
      ABSL_GUARDED_BY(responder_mu_);
  // Bounded set deduplicating concurrent PostInfo frames after resolve failure.
  absl::flat_hash_set<ResponderKey> failed_responders_
      ABSL_GUARDED_BY(responder_mu_);
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_POST_TRACKER_H_
