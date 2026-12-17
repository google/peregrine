#include "peregrine/src/internal/engine/tcp_channel_session.h"

#include <sys/types.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/chunk/chunk_tracker.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/chunk/header_flatbuf.h"
#include "peregrine/src/internal/engine/active_post.h"
#include "peregrine/src/internal/engine/assumptions.h"
#include "peregrine/src/internal/engine/peer_work_queue.h"
#include "peregrine/src/internal/engine/post.h"
#include "peregrine/src/internal/engine/post_tracker.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/chunk_trace_wire.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/clock.h"

namespace peregrine::internal {
namespace {

using ChunkStatus = ChunkTracker::ChunkStatus;

// Per-turn transmit fairness limits: stop once either the data frame count or
// payload byte budget is reached so large chunks yield after one full chunk
// while small frames still batch without extra epoll round-trips. Coalesced
// control batches flush outside this budget.
constexpr int kWriteBudget = 16;
constexpr size_t kWriteByteBudget = kChunkSize;

// Per-turn receive fairness limits: stop once the data step count, data byte
// budget, or lightweight control-frame cap is reached. Keeping the read byte
// budget larger than the write budget drains already-buffered socket data and
// coalesces ACKs, while giving 64-byte control frames (ACKs and failures) their
// own generous cap avoids biasing data turns without allowing unbounded control
// bursts to starve sibling channels.
constexpr int kReadBudget = 32;
constexpr size_t kReadByteBudget = 2 * kChunkSize;
constexpr int kControlReadBudget = 128;

// Stamps receiver timings into `chunk.trace` before ACK serialization.
void StampRxTrace(DataHeader& chunk, int rx_worker_id, ChunkStatus status,
                  uint64_t t_start_us, uint64_t t_acquired_us) {
  if (ABSL_PREDICT_TRUE(!chunk.trace.IsTraced())) return;
  chunk.trace.SetRx(rx_worker_id, status, t_start_us, t_acquired_us,
                    util::MonoNowUs());
}

}  // namespace

TcpChannelSession::TcpChannelSession(
    std::unique_ptr<Channel> channel, PeerId remote_peer,
    PeerWorkQueue& work_queue, PostTracker& tracker, EngineMetrics& metrics,
    TraceRecorder& tracer, int worker_id, OnReadReplyFn on_read_reply)
    : worker_id_(worker_id),
      remote_peer_(remote_peer),
      work_queue_(work_queue),
      tracker_(tracker),
      metrics_(metrics),
      tracer_(tracer),
      channel_(std::move(channel)),
      on_read_reply_(std::move(on_read_reply)) {
  DCHECK(channel_ != nullptr);
  DCHECK_GE(worker_id_, 0);
}

TcpChannelSession::~TcpChannelSession() { abortInFlight(); }

bool TcpChannelSession::FlushControl() {
  if (tx_.blocked || tx_.cursor.has_value()) return true;
  const std::optional<IoVec> iov = tx_.control.TakeBatch();
  if (!iov.has_value()) return true;
  const std::array<IoVec, 1> iovs = {*iov};
  tx_.cursor.emplace(iovs);
  return writeActiveTx();
}

bool TcpChannelSession::writeActiveTx() {
  DCHECK(tx_.cursor.has_value());
  const ssize_t n = channel_->Write(*tx_.cursor);
  if (ABSL_PREDICT_FALSE(n < 0)) {
    LOG(WARNING) << "worker #" << worker_id_
                 << (tx_.control.HasInflight() ? " control write failed on "
                                               : " write failed on ")
                 << *channel_;
    return false;
  }
  // Partial write / EAGAIN: pause until EPOLLOUT clears backpressure.
  if (tx_.cursor->RemainingBytes() > 0) {
    tx_.blocked = true;
    return true;
  }
  if (tx_.payload_len > 0) {
    metrics_.write.bytes.Add(tx_.payload_len);
  }
  if (ABSL_PREDICT_FALSE(tx_.traced_chunk.has_value())) {
    tracer_.RecordTxWriteDone(*tx_.traced_chunk, traceTxWorkerId());
  }
  tx_.ResetFrame();
  tx_.control.ReleaseBatch(tracker_);
  return true;
}

bool TcpChannelSession::DriveTx(bool& has_more) {
  has_more = false;
  if (tx_.blocked) return true;

  int sent = 0;
  size_t payload_bytes = 0;
  // Finish any partial frame already in flight before staging new work.
  if (tx_.cursor.has_value()) {
    const bool is_control = tx_.control.HasInflight();
    const size_t frame_payload = tx_.payload_len;
    if (!writeActiveTx()) return false;
    if (tx_.blocked) return true;
    if (!is_control) {
      ++sent;
      payload_bytes += frame_payload;
    }
  }

  // Flush coalesced control frames outside the data budget so queued ACKs never
  // consume data frame slots or wait behind a completed partial chunk.
  if (!FlushControl()) return false;
  if (tx_.blocked) return true;

  while (sent < kWriteBudget && payload_bytes < kWriteByteBudget) {
    if (!prepareNextDataTx()) return true;
    const size_t frame_payload = tx_.payload_len;
    if (!writeActiveTx()) return false;
    if (tx_.blocked) return true;
    ++sent;
    payload_bytes += frame_payload;
  }
  // Hit fairness budget without blocking; caller should re-poll without sleep.
  has_more = true;
  return true;
}

bool TcpChannelSession::DriveRx(bool& has_more, const bool peer_closed) {
  has_more = false;
  int data_steps = 0;
  size_t data_bytes = 0;
  int control_steps = 0;
  while (data_steps < kReadBudget && data_bytes < kReadByteBudget &&
         control_steps < kControlReadBudget) {
    size_t remaining = 0;
    const bool reading_header =
        std::holds_alternative<RxState::ReadingHeader>(rx_.phase);
    const ssize_t n = readOrDiscard(remaining);
    if (ABSL_PREDICT_FALSE(n < 0)) {
      LOG(WARNING) << "worker #" << worker_id_ << " read failed on "
                   << *channel_;
      return false;
    }
    // Partial read / EAGAIN, or EOF once no more buffered bytes remain.
    if (remaining > 0) {
      if (peer_closed) {
        if (n == 0) {
          VLOG(1) << "worker #" << worker_id_ << " peer closed " << *channel_;
          return false;
        }
        // Partial bytes arrived ahead of EOF; charge them to the budget and
        // keep reading so EOF is observed instead of stalling under
        // edge-triggered epoll.
        if (!reading_header) {
          data_bytes += static_cast<size_t>(n);
        }
        ++data_steps;
        continue;
      }
      return true;
    }

    // Completed the current header or payload; advance the RX state machine.
    rx_.cursor.reset();
    if (auto* hdr = std::get_if<RxState::ReadingHeader>(&rx_.phase)) {
      if (ABSL_PREDICT_FALSE(!onHeader(*hdr))) return false;
      // Header-only control frames (ACKs and failures) have no following
      // payload; charge them to the separate control cap instead of the data
      // budget.
      if (std::holds_alternative<RxState::ReadingHeader>(rx_.phase)) {
        ++control_steps;
      } else {
        ++data_steps;
        if (n > 0) data_bytes += static_cast<size_t>(n);
      }
    } else {
      onPayload();
      ++data_steps;
      if (n > 0) data_bytes += static_cast<size_t>(n);
    }
  }
  // Hit fairness budget before EAGAIN; caller must re-drive without sleeping.
  has_more = true;
  return true;
}

ssize_t TcpChannelSession::readOrDiscard(size_t& remaining) {
  if (auto* drain = std::get_if<RxState::Draining>(&rx_.phase)) {
    DCHECK_GT(drain->remaining, 0);
    const ssize_t n = channel_->Discard(drain->remaining);
    if (n > 0) drain->remaining -= static_cast<size_t>(n);
    remaining = drain->remaining;
    return n;
  }
  if (!rx_.cursor.has_value()) prepareRxCursor();
  const ssize_t n = channel_->Read(*rx_.cursor);
  remaining = rx_.cursor->RemainingBytes();
  return n;
}

void TcpChannelSession::abortInFlight() {
  // Release any acquired incoming chunk slot currently mid-read.
  if (auto* data = std::get_if<RxState::ReadingData>(&rx_.phase)) {
    const DataHeader chunk = data->header;
    std::shared_ptr<ActivePost> post = std::move(data->post);
    rx_.phase.emplace<RxState::ReadingHeader>();
    rx_.cursor.reset();
    tracker_.AbortRxChunk(chunk, std::move(post));
  }
  // Drop queued ACK and TX post references without failing posts directly;
  // peer teardown fails all posts for the peer once every channel has closed.
  tx_.control.Clear();
  tx_.ResetFrame();
}

bool TcpChannelSession::prepareNextDataTx() {
  std::optional<ChunkClaim> claim = work_queue_.TryPull();
  if (!claim.has_value()) return false;

  if (ABSL_PREDICT_FALSE(claim->post->is_rx())) {
    prepareStandalonePostInfoTx(std::move(*claim));
    return true;
  }
  // Prepend the post header once per channel unless this is a data-only reply
  // whose handle is already registered on the peer.
  const Handle handle = claim->post->handle();
  const bool need_post_info =
      !claim->post->post_info().empty() && handle != tx_.last_post_info_handle;
  if (need_post_info) tx_.last_post_info_handle = handle;
  prepareChunkTx(std::move(*claim), need_post_info);
  return true;
}

void TcpChannelSession::prepareStandalonePostInfoTx(ChunkClaim claim) {
  tx_.post = std::move(claim.post);
  const absl::Span<const Byte> post_info = tx_.post->post_info();
  DCHECK(!post_info.empty());
  tx_.payload_len = 0;
  const std::array<IoVec, 1> iovs = {
      IoVec{const_cast<Byte*>(post_info.data()), post_info.size()},
  };
  tx_.cursor.emplace(iovs);
}

void TcpChannelSession::prepareChunkTx(ChunkClaim claim,
                                       const bool include_post_info) {
  tx_.post = std::move(claim.post);
  const ActivePost& post = *tx_.post;
  const ActivePost::Req& req = post.reqs()[claim.request_index];
  const uint64_t offset = uint64_t{claim.chunk_index} * kChunkSize;
  DCHECK_LT(offset, req.total_len);
  const size_t len = std::min<uint64_t>(kChunkSize, req.total_len - offset);

  // Serialize the DataHeader and pin `post` so `req.buf` stays alive.
  DataHeader chunk = {};
  chunk.opcode = post.op() == Op::kRead ? Opcode::kReadData : Opcode::kData;
  chunk.handle = post.handle();
  chunk.len = static_cast<uint32_t>(len);
  chunk.reqid = ReqId(static_cast<ReqId::ValueType>(claim.request_index + 1));
  chunk.index = chunk_t(claim.chunk_index);
  chunk.byte_offset = offset;
  chunk.raddr = addr_t(0);
  if (ABSL_PREDICT_FALSE(post.trace_ctx().is_traced)) {
    chunk.trace.SetTraced();
    tracer_.RecordWorkerDequeued(chunk, traceTxWorkerId());
    tx_.traced_chunk = chunk;
  }
  HeaderUtil::Serialize(chunk, tx_.header);
  tx_.payload_len = len;

  // Coalesce [PostInfo, DataHeader, payload] into one writev on a new post.
  if (include_post_info) {
    const absl::Span<const Byte> post_info = post.post_info();
    DCHECK(!post_info.empty());
    const std::array<IoVec, 3> iovs = {
        IoVec{const_cast<Byte*>(post_info.data()), post_info.size()},
        IoVec{tx_.header.data(), tx_.header.size()},
        IoVec{req.buf + offset, len},
    };
    tx_.cursor.emplace(iovs);
  } else {
    const std::array<IoVec, 2> iovs = {
        IoVec{tx_.header.data(), tx_.header.size()},
        IoVec{req.buf + offset, len},
    };
    tx_.cursor.emplace(iovs);
  }
}

void TcpChannelSession::prepareRxCursor() {
  // Point `rx_.cursor` at the destination buffer for the active RX phase.
  void* dst = nullptr;
  size_t len = 0;
  if (auto* hdr = std::get_if<RxState::ReadingHeader>(&rx_.phase)) {
    // Next 64-byte wire header.
    dst = hdr->buf.data();
    len = hdr->buf.size();
  } else if (auto* info = std::get_if<RxState::ReadingPostInfo>(&rx_.phase)) {
    // Pre-sized serialized `RequestInfo` payload.
    dst = info->payload.data();
    len = info->payload.size();
  } else {
    // Zero-copy read directly into the resolved user destination buffer.
    auto& data = std::get<RxState::ReadingData>(rx_.phase);
    DCHECK_NE(data.dst, nullptr);
    dst = data.dst;
    len = data.header.len;
  }
  const std::array<IoVec, 1> iov = {IoVec{dst, len}};
  rx_.cursor.emplace(iov);
}

bool TcpChannelSession::onHeader(const RxState::ReadingHeader& hdr) {
  // Dispatch by wire opcode; unknown/corrupt headers terminate the stream.
  const std::string_view raw(reinterpret_cast<const char*>(hdr.buf.data()),
                             hdr.buf.size());
  if (DataHeader chunk; HeaderUtil::Deserialize(raw, chunk)) {
    return onDataHeader(chunk);
  }
  if (PostInfoHeader info; HeaderUtil::Deserialize(raw, info)) {
    return onPostInfoHeader(info);
  }
  if (FailureHeader failure; HeaderUtil::Deserialize(raw, failure)) {
    static_assert(assumptions::kFailureHeaderIsResponderToInitiatorOnly);
    tracker_.Fail(remote_peer_, failure.handle, /*is_initiator=*/true);
    work_queue_.Purge(failure.handle, /*is_initiator=*/true);
    return true;
  }
  LOG(WARNING) << "worker #" << worker_id_ << " invalid wire header on "
               << *channel_;
  return false;
}

bool TcpChannelSession::onDataHeader(const DataHeader& chunk) {
  // Zero-length DataHeader is an ACK for one of our outgoing chunks.
  // TODO: Cache recently accessed ActivePost weak_ptrs per session to bypass
  // tracker map lookups on consecutive chunks and ACKs.
  if (chunk.IsAck()) {
    tracer_.RecordTxAckRcvd(chunk);
    tracker_.AckTxChunk(remote_peer_, chunk, traceTxWorkerId());
    return true;
  }

  // Validate wire length and offset before looking up destination memory.
  if (ABSL_PREDICT_FALSE(chunk.len > kChunkSize)) {
    LOG(WARNING) << "worker #" << worker_id_ << " oversized chunk " << chunk;
    return false;
  }
  const uint64_t expected_offset = uint64_t{chunk.index.value()} * kChunkSize;
  if (ABSL_PREDICT_FALSE(chunk.byte_offset != expected_offset)) {
    LOG(WARNING) << "worker #" << worker_id_ << " invalid chunk offset "
                 << chunk;
    return false;
  }

  const bool is_traced = chunk.trace.IsTraced();
  const uint64_t t_start_us = is_traced ? util::MonoNowUs() : 0;

  PostTracker::AcquireRxResult acquired =
      tracker_.AcquireRxChunk(remote_peer_, chunk);
  const uint64_t t_acquired_us = is_traced ? util::MonoNowUs() : 0;
  if (ABSL_PREDICT_TRUE(acquired.state == ChunkState::kEmpty)) {
    rx_.phase.emplace<RxState::ReadingData>(RxState::ReadingData{
        .header = chunk,
        .dst = acquired.dst,
        .post = std::move(acquired.post),
        .t_start_us = t_start_us,
        .t_acquired_us = t_acquired_us,
    });
  } else {
    if (acquired.state == ChunkState::kInvalid) {
      LOG(WARNING) << "worker #" << worker_id_ << " invalid chunk " << chunk;
    }
    rx_.phase.emplace<RxState::Draining>(RxState::Draining{
        .header = chunk,
        .remaining = chunk.len,
        .ack_after = acquired.state == ChunkState::kDone,
        .t_start_us = t_start_us,
        .t_acquired_us = t_acquired_us,
    });
  }
  return true;
}

bool TcpChannelSession::onPostInfoHeader(const PostInfoHeader& info) {
  if (ABSL_PREDICT_FALSE(info.len == 0 ||
                         info.len > PostInfoHeader::kMaxPayloadBytes)) {
    LOG(WARNING) << "worker #" << worker_id_ << " invalid post info length "
                 << info;
    return false;
  }
  // Drain duplicate PostInfo frames on sibling channels without allocating a
  // payload buffer or deserializing/validating RequestInfos.
  const PostTracker::ResponderStatus status =
      tracker_.LookupResponder(remote_peer_, info.handle);
  if (status != PostTracker::ResponderStatus::kUnknown) {
    if (status == PostTracker::ResponderStatus::kFailed) {
      tx_.control.AppendFailure(info.handle);
    }
    rx_.phase.emplace<RxState::Draining>(RxState::Draining{
        .remaining = info.len,
        .ack_after = false,
    });
    return true;
  }
  rx_.phase.emplace<RxState::ReadingPostInfo>(RxState::ReadingPostInfo{
      .header = info,
      .payload = std::string(info.len, '\0'),
  });
  return true;
}

void TcpChannelSession::onPayload() {
  if (auto* info = std::get_if<RxState::ReadingPostInfo>(&rx_.phase)) {
    // Re-check before deserializing in case a sibling channel registered or
    // failed this post while we were reading its payload.
    const PostTracker::ResponderStatus status =
        tracker_.LookupResponder(remote_peer_, info->header.handle);
    if (status == PostTracker::ResponderStatus::kFailed) {
      tx_.control.AppendFailure(info->header.handle);
    } else if (status == PostTracker::ResponderStatus::kUnknown) {
      // Register incoming post requests; notify sender on parse/resolve
      // failure.
      std::vector<RequestInfo> reqs;
      if (ABSL_PREDICT_FALSE(!HeaderUtil::Deserialize(info->payload, reqs))) {
        LOG(WARNING) << "worker #" << worker_id_
                     << " invalid post info payload";
        tx_.control.AppendFailure(info->header.handle);
      } else if (absl::StatusOr<std::shared_ptr<ActivePost>> post =
                     tracker_.AddResponder(remote_peer_, info->header.handle,
                                           reqs, info->header.metadata,
                                           util::MonoNowUs());
                 post.ok()) {
        if ((*post)->op() == Op::kRead) {
          if (on_read_reply_ != nullptr) {
            on_read_reply_(std::move(*post));
          } else {
            tracker_.Fail(remote_peer_, info->header.handle,
                          /*is_initiator=*/false);
            tx_.control.AppendFailure(info->header.handle);
          }
        }
      } else if (!absl::IsAlreadyExists(post.status())) {
        tx_.control.AppendFailure(info->header.handle);
      }
    }
  } else if (auto* data = std::get_if<RxState::ReadingData>(&rx_.phase)) {
    // Queue the ACK and defer `CompleteRxChunk` until the ACK batch finishes
    // writing to the channel.
    DataHeader chunk = data->header;
    std::shared_ptr<ActivePost> post = std::move(data->post);
    const uint64_t t_start_us = data->t_start_us;
    const uint64_t t_acquired_us = data->t_acquired_us;
    rx_.phase.emplace<RxState::ReadingHeader>();
    StampRxTrace(chunk, traceRxWorkerId(), ChunkStatus::kEmpty, t_start_us,
                 t_acquired_us);
    tx_.control.AppendAck(chunk, std::move(post));
    return;
  } else if (auto* drain = std::get_if<RxState::Draining>(&rx_.phase)) {
    if (drain->ack_after) {
      StampRxTrace(drain->header, traceRxWorkerId(), ChunkStatus::kDone,
                   drain->t_start_us, drain->t_acquired_us);
      tx_.control.AppendAck(drain->header);
    }
  }
  rx_.phase.emplace<RxState::ReadingHeader>();
}

}  // namespace peregrine::internal
