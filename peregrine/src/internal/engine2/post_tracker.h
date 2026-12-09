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
// - Initiator and responder table locks are never nested; per-chunk updates run
//   under per-post locks outside table locks; completion callbacks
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

  // Per-post progress and completion state shared by the tracker, queued TX
  // posts, and active RX reads. Each post either receives payload bytes
  // (initiator read or responder write) or sends payload bytes and tracks ACKs
  // (initiator write or responder read). Dropping the last `shared_ptr` after
  // reaching a terminal state invokes `on_done` outside all tracker locks.
  struct PostState {
    // Per-request buffer bounds and slice into the post's flat chunk storage.
    struct Req {
      // Destination buffer for incoming payload bytes; null for outgoing posts.
      Byte* rx_buf = nullptr;
      uint64_t total_len = 0;
      uint32_t chunk_base = 0;  // Starting offset in the flat chunk array.
      uint32_t nchunks = 0;
    };

    ~PostState();

    // Sets the completion callback invoked once from ~PostState().
    void SetOnDone(OnDone cb) ABSL_LOCKS_EXCLUDED(mu) {
      absl::MutexLock lock(mu);
      on_done = std::move(cb);
    }

    // Immutable metadata set once at creation.
    Handle handle = kInvalidHandle;
    PeerId peer;
    Op op = Op::kWrite;
    bool is_initiator = false;
    uint64_t start_mono_us = 0;
    TraceContext trace_ctx;
    std::vector<Req> reqs;  // Indexed by reqid - 1.

    // Mutable per-post progress (never held across callbacks or table locks).
    mutable absl::Mutex mu;
    // Per-chunk receive state for RX posts, indexed by `chunk_base + index`.
    std::vector<ChunkState> rx_chunks ABSL_GUARDED_BY(mu);
    // Per-chunk ACK bitset (1 bit/chunk) for TX posts, indexed by
    // `chunk_base + index`.
    std::vector<uint64_t> tx_acked_bits ABSL_GUARDED_BY(mu);
    // Unacked chunks remaining per request (indexed by `reqid - 1`); populated
    // only for traced initiator writes to emit `kRequestDone`.
    std::vector<uint32_t> tx_req_remaining ABSL_GUARDED_BY(mu);
    uint32_t remaining_chunks ABSL_GUARDED_BY(mu) = 0;
    Status terminal_status ABSL_GUARDED_BY(mu) = Status::kInProgress;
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

  // Registers an initiator post under `handle` bound to `peer` (op inferred
  // from the first request). Holding the returned `shared_ptr` defers
  // completion/failure delivery until TX finishes. Returns `AlreadyExists` if
  // `handle` is already active.
  absl::StatusOr<std::shared_ptr<PostState>> AddInitiator(
      Handle handle, const PeerId& peer, absl::Span<const Request> reqs,
      absl::Span<const RequestInfo> req_infos, OnDone on_complete,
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

  // Acquires an RX chunk slot and destination buffer for an incoming data
  // header, routing directly by opcode (`kReadData` -> peer-bound initiator
  // read; `kData` -> responder write). Holding `*post_out` keeps completion
  // deferred until ReleaseRxChunk() drops it.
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
  bool addResponderWrite(PostState& post, const Metadata& metadata,
                         absl::Span<const RequestInfo> reqs);
  bool addResponderRead(PostState& post, const Metadata& metadata,
                        absl::Span<const RequestInfo> reqs, ReadReply& reply);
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
