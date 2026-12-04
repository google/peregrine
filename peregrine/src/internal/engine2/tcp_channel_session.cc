#include "peregrine/src/internal/engine2/tcp_channel_session.h"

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
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/chunk/chunk_tracker.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/chunk/header_flatbuf.h"
#include "peregrine/src/internal/engine2/assumptions.h"
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/post_tracker.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/chunk_trace_wire.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/clock.h"

namespace peregrine::internal::engine2 {
namespace {

using ChunkStatus = ChunkTracker::ChunkStatus;

// Max frames written per `DriveTx()` call before yielding to RX/other channels.
constexpr int kWriteBudget = 16;

// Max header/payload steps read per `DriveRx()` call before yielding (32 steps
// = 16 header+payload frames, matching `kWriteBudget`).
constexpr int kReadBudget = 32;

// Scratch buffer size used when discarding unwanted chunk payloads.
constexpr size_t kDrainBufSize = 64 * 1024;

// Stamps receiver timings into `chunk.trace` before ACK serialization.
void StampRxTrace(DataHeader& chunk, int rx_worker_id, ChunkStatus status,
                  uint64_t t_start_us, uint64_t t_acquired_us) {
  if (ABSL_PREDICT_TRUE(!chunk.trace.IsTraced())) return;
  chunk.trace.SetRx(rx_worker_id, status, t_start_us, t_acquired_us,
                    util::MonoNowUs());
}

}  // namespace

TcpChannelSession::TcpChannelSession(std::unique_ptr<Channel> channel,
                                     PeerId remote_peer,
                                     PeerWorkQueue& work_queue,
                                     PostTracker& tracker,
                                     EngineMetrics& metrics,
                                     TraceRecorder& tracer, int worker_id,
                                     OnReadReplyFn on_read_reply)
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

bool TcpChannelSession::DriveTx(bool& has_more) {
  has_more = false;
  if (tx_.blocked) return true;

  for (int sent = 0; sent < kWriteBudget; ++sent) {
    // Stage the next frame if no partial write is in progress.
    if (!tx_.cursor.has_value() && !prepareNextTx()) {
      return true;
    }
    const ssize_t n = channel_->Write(*tx_.cursor);
    if (ABSL_PREDICT_FALSE(n < 0)) {
      LOG(WARNING) << "worker #" << worker_id_ << " write failed on "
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
  }
  // Hit fairness budget without blocking; caller should re-poll without sleep.
  has_more = true;
  return true;
}

bool TcpChannelSession::DriveRx(bool& has_more, const bool peer_closed) {
  has_more = false;
  for (int steps = 0; steps < kReadBudget; ++steps) {
    if (!rx_.cursor.has_value()) prepareRxCursor();

    const ssize_t n = channel_->Read(*rx_.cursor);
    if (ABSL_PREDICT_FALSE(n < 0)) {
      LOG(WARNING) << "worker #" << worker_id_ << " read failed on "
                   << *channel_;
      return false;
    }
    // Partial read / EAGAIN, or EOF once no more buffered bytes remain.
    if (rx_.cursor->RemainingBytes() > 0) {
      if (peer_closed) {
        if (n == 0) {
          LOG(INFO) << "worker #" << worker_id_ << " peer closed " << *channel_;
          return false;
        }
        // `TcpSocket::Recv` returns `n > 0` when EOF follows partial bytes;
        // re-read so EOF is observed instead of stalling under EPOLLET.
        continue;
      }
      return true;
    }

    // Completed the current header or payload; advance the RX state machine.
    rx_.cursor.reset();
    if (auto* hdr = std::get_if<RxState::ReadingHeader>(&rx_.phase)) {
      if (ABSL_PREDICT_FALSE(!onHeader(*hdr))) return false;
    } else {
      onPayload();
    }
  }
  // Hit fairness budget before EAGAIN; caller must re-drive without sleeping.
  has_more = true;
  return true;
}

void TcpChannelSession::abortInFlight() {
  // Release any acquired incoming chunk slot so it doesn't stay stuck kBusy.
  if (auto* data = std::get_if<RxState::ReadingData>(&rx_.phase)) {
    const DataHeader chunk = data->header;
    std::shared_ptr<PostTracker::PostState> post = std::move(data->post);
    rx_.phase.emplace<RxState::ReadingHeader>();
    rx_.cursor.reset();
    tracker_.ReleaseRxChunk(chunk, post, /*success=*/false);
  }
  // Fail any in-flight outgoing post and purge remaining queued chunks before
  // dropping our reference so its pin releases once every worker drops it.
  if (tx_.post != nullptr) {
    std::shared_ptr<const QueuedPost> post = std::move(tx_.post);
    tx_.ResetFrame();
    if (const std::shared_ptr<PostTracker::PostState>& state = post->state();
        state != nullptr) {
      tracker_.Fail(state->peer, state->handle, state->is_initiator);
      work_queue_.Purge(state->handle, state->is_initiator);
    } else {
      work_queue_.Purge(post->post.handle);
    }
  }
}

bool TcpChannelSession::prepareNextTx() {
  // 1. Flush all queued control frames together ahead of bulk data chunks.
  if (const std::optional<IoVec> iov = tx_.control.TakeBatch();
      iov.has_value()) {
    const std::array<IoVec, 1> iovs = {*iov};
    tx_.cursor.emplace(iovs);
    return true;
  }
  // 2. Pull the next work item from the peer's queue.
  std::optional<ChunkClaim> claim = work_queue_.TryPull();
  if (!claim.has_value()) return false;

  if (ABSL_PREDICT_FALSE(claim->post->control_only)) {
    prepareStandalonePostInfoTx(*claim);
    return true;
  }
  // Prepend the post header once per channel unless this is a data-only reply
  // whose handle is already registered on the peer.
  const Handle handle = claim->post->post.handle;
  const bool need_post_info =
      !claim->post->post_info.empty() && handle != tx_.last_post_info_handle;
  if (need_post_info) tx_.last_post_info_handle = handle;
  prepareChunkTx(*claim, need_post_info);
  return true;
}

void TcpChannelSession::prepareStandalonePostInfoTx(const ChunkClaim& claim) {
  const QueuedPost& post = *claim.post;
  DCHECK(!post.post_info.empty());
  tx_.post = claim.post;
  tx_.payload_len = 0;
  const std::array<IoVec, 1> iovs = {
      IoVec{const_cast<Byte*>(post.post_info.data()), post.post_info.size()},
  };
  tx_.cursor.emplace(iovs);
}

void TcpChannelSession::prepareChunkTx(const ChunkClaim& claim,
                                       const bool include_post_info) {
  const QueuedPost& post = *claim.post;
  const RequestInfo& info = post.req_infos[claim.request_index];
  const Request& req = post.post.requests[claim.request_index];
  const uint64_t offset = uint64_t{claim.chunk_index} * kChunkSize;
  DCHECK_LT(offset, info.total_len);
  const size_t len = std::min<uint64_t>(kChunkSize, info.total_len - offset);

  // Serialize the DataHeader and pin `post` so `req.laddr` stays alive.
  DataHeader chunk = {};
  chunk.opcode = Opcode::kData;
  chunk.handle = post.post.handle;
  chunk.len = static_cast<uint32_t>(len);
  chunk.reqid = info.reqid;
  chunk.index = chunk_t(claim.chunk_index);
  chunk.byte_offset = offset;
  chunk.raddr =
      info.raddr.value() == 0 ? addr_t(0) : addr_t(info.raddr.value() + offset);
  if (ABSL_PREDICT_FALSE(post.post.trace_ctx.is_traced)) {
    chunk.trace.SetTraced();
    tracer_.RecordWorkerDequeued(chunk, traceTxWorkerId());
    tx_.traced_chunk = chunk;
  }
  HeaderUtil::Serialize(chunk, tx_.header);
  tx_.post = claim.post;
  tx_.payload_len = len;

  // Coalesce [PostInfo, DataHeader, payload] into one writev on a new post.
  if (include_post_info) {
    DCHECK(!post.post_info.empty());
    const std::array<IoVec, 3> iovs = {
        IoVec{const_cast<Byte*>(post.post_info.data()), post.post_info.size()},
        IoVec{tx_.header.data(), tx_.header.size()},
        IoVec{const_cast<Byte*>(req.laddr + offset), len},
    };
    tx_.cursor.emplace(iovs);
  } else {
    const std::array<IoVec, 2> iovs = {
        IoVec{tx_.header.data(), tx_.header.size()},
        IoVec{const_cast<Byte*>(req.laddr + offset), len},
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
  } else if (auto* data = std::get_if<RxState::ReadingData>(&rx_.phase)) {
    // Zero-copy read directly into the resolved user destination buffer.
    DCHECK_NE(data->dst, nullptr);
    dst = data->dst;
    len = data->header.len;
  } else {
    // Discard unwanted payload bytes into the lazily allocated scratch buffer.
    auto& drain = std::get<RxState::Draining>(rx_.phase);
    if (rx_.drain_buf.empty()) rx_.drain_buf.resize(kDrainBufSize);
    dst = rx_.drain_buf.data();
    len = std::min(drain.remaining, kDrainBufSize);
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
  // TODO: Cache recently accessed PostState weak_ptrs per session to bypass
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

  std::shared_ptr<PostTracker::PostState> post;
  Byte* dst = nullptr;
  const PostTracker::ChunkState status =
      tracker_.AcquireRxChunk(remote_peer_, chunk, &post, &dst);
  const uint64_t t_acquired_us = is_traced ? util::MonoNowUs() : 0;
  if (ABSL_PREDICT_TRUE(status == PostTracker::ChunkState::kEmpty)) {
    rx_.phase.emplace<RxState::ReadingData>(RxState::ReadingData{
        .header = chunk,
        .dst = dst,
        .post = std::move(post),
        .t_start_us = t_start_us,
        .t_acquired_us = t_acquired_us,
    });
  } else {
    if (status == PostTracker::ChunkState::kInvalid) {
      LOG(WARNING) << "worker #" << worker_id_ << " invalid chunk " << chunk;
    }
    rx_.phase.emplace<RxState::Draining>(RxState::Draining{
        .header = chunk,
        .remaining = chunk.len,
        .ack_after = status == PostTracker::ChunkState::kDone,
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
      } else if (PostTracker::ResponderResult res = tracker_.AddResponder(
                     remote_peer_, info->header.handle, reqs,
                     info->header.metadata, util::MonoNowUs());
                 !res.accepted) {
        tx_.control.AppendFailure(info->header.handle);
      } else if (res.read_reply.has_value()) {
        if (on_read_reply_ != nullptr) {
          on_read_reply_(std::move(*res.read_reply));
        } else {
          tracker_.Fail(remote_peer_, info->header.handle,
                        /*is_initiator=*/false);
          tracker_.Unpin(*res.read_reply->state);
          tx_.control.AppendFailure(info->header.handle);
        }
      }
    }
  } else if (auto* data = std::get_if<RxState::ReadingData>(&rx_.phase)) {
    // Release chunk slot, update post completion, and queue ACK.
    DataHeader chunk = data->header;
    std::shared_ptr<PostTracker::PostState> post = std::move(data->post);
    const uint64_t t_start_us = data->t_start_us;
    const uint64_t t_acquired_us = data->t_acquired_us;
    rx_.phase.emplace<RxState::ReadingHeader>();
    tracker_.ReleaseRxChunk(chunk, post, /*success=*/true);
    StampRxTrace(chunk, traceRxWorkerId(), ChunkStatus::kEmpty, t_start_us,
                 t_acquired_us);
    tx_.control.AppendAck(chunk);
    return;
  } else if (auto* drain = std::get_if<RxState::Draining>(&rx_.phase)) {
    // Advance drain counter; re-ACK if this was a completed duplicate chunk.
    drain->remaining -= std::min(drain->remaining, kDrainBufSize);
    if (drain->remaining > 0) return;
    if (drain->ack_after) {
      StampRxTrace(drain->header, traceRxWorkerId(), ChunkStatus::kDone,
                   drain->t_start_us, drain->t_acquired_us);
      tx_.control.AppendAck(drain->header);
    }
  }
  rx_.phase.emplace<RxState::ReadingHeader>();
}

}  // namespace peregrine::internal::engine2
