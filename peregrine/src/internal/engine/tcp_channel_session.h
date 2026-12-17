#ifndef PEREGRINE_SRC_INTERNAL_ENGINE_TCP_CHANNEL_SESSION_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE_TCP_CHANNEL_SESSION_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/functional/any_invocable.h"
#include "absl/log/check.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/chunk/header_flatbuf.h"
#include "peregrine/src/internal/engine/active_post.h"
#include "peregrine/src/internal/engine/peer_work_queue.h"
#include "peregrine/src/internal/engine/post_tracker.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal {

// Drives non-blocking TCP wire framing (writes, reads, and ACKs) on one
// `Channel`.
//
// Thread-safety: Thread-compatible; owned and driven by a single worker thread.
class TcpChannelSession final {
 public:
  // Invoked when a new incoming remote read is accepted, transferring its
  // pre-acquired TX pin to the caller.
  using OnReadReplyFn = absl::AnyInvocable<void(std::shared_ptr<ActivePost>)>;

  // Creates a session over the given channel to the remote peer. The work
  // queue, tracker, metrics, and tracer must outlive the session.
  TcpChannelSession(std::unique_ptr<Channel> channel, PeerId remote_peer,
                    PeerWorkQueue& work_queue, PostTracker& tracker,
                    EngineMetrics& metrics, TraceRecorder& tracer,
                    int worker_id, OnReadReplyFn on_read_reply = nullptr);

  DISALLOW_COPY(TcpChannelSession);
  DISALLOW_MOVE(TcpChannelSession);

  // Releases any mid-read incoming chunk and drops in-flight post references
  // without failing posts directly; peer teardown fails posts once all channels
  // for the peer have closed.
  ~TcpChannelSession();

  // Returns the remote peer served by this session.
  const PeerId& remote_peer() const { return remote_peer_; }

  // Returns the underlying file descriptor of this session's channel.
  fd_t fd() const { return channel_->GetFd(); }

  // Returns true iff sending is currently paused due to backpressure.
  bool IsTxBlocked() const { return tx_.blocked; }

  // Marks the session writable again after backpressure clears.
  void ClearTxBlocked() { tx_.blocked = false; }

  // Returns true iff control frames (ACK or failure) are waiting to be sent.
  bool HasPendingControl() const { return !tx_.control.Empty(); }

  // Flushes queued control frames immediately when the transmit path is idle
  // and no partial frame is in flight, releasing completed RX chunks once the
  // batch writes out. No-ops without disturbing stream framing when a write is
  // already in progress or paused on backpressure; returns false on fatal write
  // error.
  bool FlushControl();

  // Sends pending control frames and outgoing data chunks until backpressure or
  // the per-turn data frame or payload byte budget is reached. Indicates via
  // the output flag when more work may remain; returns false on fatal write
  // error.
  bool DriveTx(bool& has_more);

  // Reads and processes incoming frames until backpressure or the per-turn
  // data step, data byte, or control-frame budget is reached. Indicates via the
  // output flag when a budget was reached before EAGAIN. Set the close flag
  // when the peer has closed its write side. Returns false on fatal error,
  // protocol error, or EOF.
  bool DriveRx(bool& has_more, bool peer_closed = false);

 private:
  // Coalesces outgoing 64-byte control frames (ACKs and failures) so all frames
  // queued during a receive round flush in a single write call.
  //
  // Uses two buffers — one accumulating newly queued frames and one backing the
  // active transmit cursor — swapped in O(1) when staging the next batch. Two
  // buffers keep the in-flight buffer's memory stable across partial writes
  // while new frames continue appending, serialize directly into the pending
  // buffer without per-frame allocations, and preserve allocated capacity
  // across steady-state sends.
  class ControlBuffer {
   public:
    bool Empty() const { return pending_.empty() && inflight_.empty(); }

    bool HasInflight() const { return !inflight_.empty(); }

    void AppendAck(DataHeader chunk,
                   std::shared_ptr<ActivePost> post = nullptr) {
      if (post != nullptr) {
        pending_acks_.emplace_back(chunk, std::move(post));
      }
      chunk.len = 0;
      DCHECK(chunk.IsAck());
      std::array<Byte, HeaderUtil::kSize> buf;
      HeaderUtil::Serialize(chunk, buf);
      pending_.insert(pending_.end(), buf.begin(), buf.end());
    }

    void AppendFailure(Handle handle) {
      FailureHeader failure = {};
      failure.opcode = Opcode::kFailure;
      failure.handle = handle;
      failure.len = 0;
      std::array<Byte, HeaderUtil::kSize> buf;
      HeaderUtil::Serialize(failure, buf);
      pending_.insert(pending_.end(), buf.begin(), buf.end());
    }

    std::optional<IoVec> TakeBatch() {
      if (pending_.empty()) return std::nullopt;
      DCHECK(inflight_.empty());
      DCHECK(inflight_acks_.empty());
      inflight_.swap(pending_);
      inflight_acks_.swap(pending_acks_);
      return IoVec{inflight_.data(), inflight_.size()};
    }

    void ReleaseBatch(PostTracker& tracker) {
      if (inflight_.empty()) return;
      // Retain steady-state capacity, but force-free oversized heap memory
      // after a transient backpressure burst.
      inflight_.clear();
      if (inflight_.capacity() > kMaxRetainedBytes) {
        std::vector<Byte>().swap(inflight_);
      }
      for (auto& [chunk, post] : inflight_acks_) {
        tracker.CompleteRxChunk(chunk, std::move(post));
      }
      inflight_acks_.clear();
      if (inflight_acks_.capacity() > kMaxRetainedAcks) {
        std::vector<PendingAck>().swap(inflight_acks_);
      }
    }

    void Clear() {
      pending_.clear();
      inflight_.clear();
      inflight_acks_.clear();
      pending_acks_.clear();
    }

   private:
    using PendingAck = std::pair<DataHeader, std::shared_ptr<ActivePost>>;

    // Upper bounds on retained buffer capacity after a transient burst.
    static constexpr size_t kMaxRetainedBytes = 64 * 1024;
    static constexpr size_t kMaxRetainedAcks =
        kMaxRetainedBytes / HeaderUtil::kSize;

    std::vector<Byte> pending_;
    std::vector<Byte> inflight_;
    std::vector<PendingAck> pending_acks_;
    std::vector<PendingAck> inflight_acks_;
  };

  // Outgoing send queue and active frame state (never moved while active).
  struct TxState {
    bool blocked = false;
    ControlBuffer control;
    // Most recent post handle whose PostInfo was sent on this channel.
    Handle last_post_info_handle = kInvalidHandle;

    // Keeps caller's payload buffer and pre-serialized post info alive while
    // the transmit cursor points into them.
    std::shared_ptr<const ActivePost> post;
    // Inline storage for the active data chunk header (avoids heap allocation).
    std::array<Byte, HeaderUtil::kSize> header = {};
    std::optional<IoVecCursor> cursor;
    // Payload bytes carried by the active data chunk frame (0 for control).
    size_t payload_len = 0;
    // Set only for traced data chunks so `DriveTx` can record `kTxWriteDone`.
    std::optional<DataHeader> traced_chunk;

    void ResetFrame() {
      cursor.reset();
      post.reset();
      payload_len = 0;
      traced_chunk.reset();
    }
  };

  // Incoming stream state: reading a 64B header or one of three payload phases.
  struct RxState {
    struct ReadingHeader {
      std::array<Byte, HeaderUtil::kSize> buf;
    };
    struct ReadingPostInfo {
      PostInfoHeader header = {};
      std::string payload;
    };
    struct ReadingData {
      DataHeader header = {};
      Byte* dst = nullptr;
      // Acquired RX chunk owner; must be released on completion or abort.
      std::shared_ptr<ActivePost> post;
      // Receiver timestamps (0 when untraced) piggybacked onto the ACK.
      uint64_t t_start_us = 0;
      uint64_t t_acquired_us = 0;
    };
    // Discards bytes of unknown, duplicate, or invalid chunks safely.
    struct Draining {
      DataHeader header = {};
      size_t remaining = 0;
      // True when draining an already-completed duplicate chunk to re-ACK it.
      bool ack_after = false;
      // Receiver timestamps (0 when untraced) piggybacked onto a re-ACK.
      uint64_t t_start_us = 0;
      uint64_t t_acquired_us = 0;
    };

    std::variant<ReadingHeader, ReadingPostInfo, ReadingData, Draining> phase;
    std::optional<IoVecCursor> cursor;
  };

  // Drives the staged transmit cursor to completion, backpressure, or error,
  // recording data metrics/traces and releasing any in-flight control batch on
  // completion. Returns false on fatal write error.
  bool writeActiveTx();

  // Stages the next outgoing data or post-info frame from the peer queue.
  // Returns false if idle.
  bool prepareNextDataTx();

  // Stages a standalone `PostInfo` frame with no data payload (used for
  // `Op::kRead`).
  void prepareStandalonePostInfoTx(ChunkClaim claim);

  // Stages a `Data` chunk frame for `claim`, optionally prepending `PostInfo`.
  void prepareChunkTx(ChunkClaim claim, bool include_post_info);

  // Runs one `Discard` (in `Draining`) or `Read` (in all other RX phases) for
  // the active phase, writing bytes left in the phase to `remaining`.
  // Returns bytes consumed (>= 0) or -1 on error.
  ssize_t readOrDiscard(size_t& remaining);

  // Sets up the receive cursor for the active receive phase.
  void prepareRxCursor();

  // Dispatches a completed wire header. Returns false on protocol error.
  bool onHeader(const RxState::ReadingHeader& hdr);

  // Processes an incoming `DataHeader` (ACK or data chunk).
  bool onDataHeader(const DataHeader& chunk);

  // Processes an incoming `PostInfoHeader`.
  bool onPostInfoHeader(const PostInfoHeader& info);

  // Completes the current incoming payload and advances receive state.
  void onPayload();

  // Releases any acquired incoming chunk and drops in-flight post references
  // without failing posts directly.
  void abortInFlight();

  // `TraceRecorder` / `ChromeTraceExporter` identify sender tracks by positive
  // 1-based worker IDs and remote receiver tracks by negative 1-based IDs.
  int traceTxWorkerId() const { return worker_id_ + 1; }
  int traceRxWorkerId() const { return -(worker_id_ + 1); }

 private:
  const int worker_id_;
  const PeerId remote_peer_;

  // Non-owning, thread-safe references; all must outlive this session.
  PeerWorkQueue& work_queue_;
  PostTracker& tracker_;
  EngineMetrics& metrics_;
  TraceRecorder& tracer_;

  // Owned, single-threaded per-channel state.
  std::unique_ptr<Channel> channel_;
  OnReadReplyFn on_read_reply_;
  TxState tx_;
  RxState rx_;
};

}  // namespace peregrine::internal

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE_TCP_CHANNEL_SESSION_H_
