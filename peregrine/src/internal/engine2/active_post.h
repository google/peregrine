#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_ACTIVE_POST_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_ACTIVE_POST_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal::engine2 {

// Per-chunk receive state for incoming payload transfers.
enum class ChunkState : uint8_t {
  kEmpty = 0,  // Not yet received.
  kBusy,       // Currently being received by a worker.
  kDone,       // Fully received.
  kInvalid,    // Out-of-bounds header or post no longer active.
};

// Progress and completion state for a single active transfer.
//
// Each post either receives incoming payload bytes (initiator read or
// responder write) or sends payload bytes and tracks incoming ACKs (initiator
// write or responder read). Holding a `shared_ptr` keeps the transfer's
// buffers pinned; once the post completes or fails and the last reference is
// dropped, the completion callback runs outside all locks.
//
// Thread-safety: This class is thread-safe.
class ActivePost final {
 public:
  using OnDone = absl::AnyInvocable<void(Status)>;

  // Immutable identity and tracing context set at creation.
  struct Info {
    Handle handle = kInvalidHandle;
    PeerId peer;
    Op op = Op::kWrite;
    bool is_initiator = false;
    uint64_t start_mono_us = 0;
    TraceContext trace_ctx;
  };

  // Immutable per-request buffer bounds and slice into flat chunk storage.
  struct Req {
    // Destination buffer for receiving posts; source buffer for sending posts.
    Byte* buf = nullptr;
    uint64_t total_len = 0;
    uint32_t chunk_base = 0;  // Starting offset in the flat chunk array.
    uint32_t nchunks = 0;
  };

  // Outcome of attempting to claim an incoming chunk for receiving.
  struct AcquireResult {
    ChunkState state = ChunkState::kInvalid;
    // Destination buffer address; non-null only when the chunk was newly
    // claimed (state == kEmpty).
    Byte* dst = nullptr;
  };

  // Outcome of recording an outgoing chunk acknowledgment.
  struct AckResult {
    bool req_done = false;   // True if this ACK completed a traced request.
    bool post_done = false;  // True if this ACK completed the entire post.
  };

  // Creates a receiving post with one destination buffer per request. Returns
  // nullptr if request descriptors or buffers are invalid.
  static std::shared_ptr<ActivePost> CreateRx(
      Info info, absl::Span<const RequestInfo> req_infos,
      absl::Span<Byte* const> rx_bufs, OnDone on_done = nullptr);

  // Creates a sending post with one source buffer per request that tracks
  // incoming chunk acknowledgments. Returns nullptr if request descriptors or
  // buffers are invalid.
  static std::shared_ptr<ActivePost> CreateTx(
      Info info, absl::Span<const RequestInfo> req_infos,
      absl::Span<Byte* const> tx_bufs, OnDone on_done = nullptr);

  DISALLOW_COPY(ActivePost);
  DISALLOW_MOVE(ActivePost);

  ~ActivePost();

  Handle handle() const { return info_.handle; }
  const PeerId& peer() const { return info_.peer; }
  Op op() const { return info_.op; }
  bool is_initiator() const { return info_.is_initiator; }
  bool is_rx() const { return is_rx_; }
  uint64_t start_mono_us() const { return info_.start_mono_us; }
  const TraceContext& trace_ctx() const { return info_.trace_ctx; }
  absl::Span<const Req> reqs() const { return reqs_; }
  absl::Span<const Byte> post_info() const { return post_info_; }

  // Attaches the pre-serialized PostInfo wire frame shared read-only across
  // channels. Must be called at most once before the post is enqueued for
  // transmission.
  void SetPostInfo(std::vector<Byte> post_info);

  // Sets the completion callback invoked once when the post is destroyed after
  // reaching a terminal state.
  void SetOnDone(OnDone cb) ABSL_LOCKS_EXCLUDED(mu_);

  // Claims an incoming chunk for receiving if it has not been started yet,
  // returning its prior state and destination buffer address on success.
  // Returns kInvalid if the header is out of bounds or the post is no longer
  // active.
  AcquireResult AcquireRx(const DataHeader& chunk) ABSL_LOCKS_EXCLUDED(mu_);

  // Marks a previously claimed incoming chunk as received. Returns true if
  // this call finished the entire post.
  bool CompleteRx(const DataHeader& chunk) ABSL_LOCKS_EXCLUDED(mu_);

  // Releases a previously claimed incoming chunk back to unreceived so it can
  // be retried after a receive abort.
  void AbortRx(const DataHeader& chunk) ABSL_LOCKS_EXCLUDED(mu_);

  // Records an acknowledgment for an outgoing chunk, ignoring duplicates and
  // invalid headers.
  AckResult AckTx(const DataHeader& chunk) ABSL_LOCKS_EXCLUDED(mu_);

  // Attempts to transition an in-progress post to failed. Returns true if this
  // call performed the transition, or false if the post was already terminal.
  bool TryFail() ABSL_LOCKS_EXCLUDED(mu_);

  // Returns true iff the post has not yet completed or failed.
  bool IsInProgress() const ABSL_LOCKS_EXCLUDED(mu_);

 private:
  static constexpr uint32_t kBitsPerWord = 64;

  ActivePost(Info info, std::vector<Req> reqs, bool is_rx, OnDone on_done);

  static std::optional<std::vector<Req>> buildReqs(
      absl::Span<const RequestInfo> req_infos, absl::Span<Byte* const> bufs);
  static bool isValidRxChunk(const Req& req, const DataHeader& chunk);
  const Req* findReq(ReqId reqid) const;
  std::optional<uint32_t> chunkIndex(const DataHeader& chunk) const;

  const Info info_;
  const bool is_rx_;
  // TODO: Consider absl::InlinedVector for reqs_ / post_info_ / chunk state
  // arrays if profiling shows per-post heap allocations matter for bounded
  // request counts.
  const std::vector<Req> reqs_;  // Dense 1-based requests stored at reqid - 1.
  // Pre-serialized PostInfo frame set once before enqueueing for TX; empty for
  // data-only responder replies and incoming responder writes.
  std::vector<Byte> post_info_;

  mutable absl::Mutex mu_;
  // Per-chunk receive state for incoming posts.
  std::vector<ChunkState> rx_chunks_ ABSL_GUARDED_BY(mu_);
  // Per-chunk acknowledgment bitset (1 bit per chunk) for outgoing posts.
  std::vector<uint64_t> tx_acked_bits_ ABSL_GUARDED_BY(mu_);
  // Unacknowledged chunks remaining per request; populated only when tracing
  // outgoing writes.
  std::vector<uint32_t> tx_req_remaining_ ABSL_GUARDED_BY(mu_);
  uint32_t remaining_chunks_ ABSL_GUARDED_BY(mu_) = 0;
  Status terminal_status_ ABSL_GUARDED_BY(mu_) = Status::kInProgress;
  // Invoked once from the destructor after reaching a terminal state.
  OnDone on_done_ ABSL_GUARDED_BY(mu_);
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_ACTIVE_POST_H_
