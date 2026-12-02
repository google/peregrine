#include "peregrine/src/internal/transfer/transfer.h"

#include <sys/types.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/assumptions.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/channel/channel_type.h"
#include "peregrine/src/internal/chunk/chunk_tracker.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/chunk/header_flatbuf.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/request/request_tracker.h"
#include "peregrine/src/internal/trace/chunk_trace_wire.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/clock.h"

namespace peregrine::internal {

namespace {
using ChunkStatus = ChunkTracker::ChunkStatus;

// Stamps receiver timings into chunk.trace before sendAck() echoes it to the
// sender.
void StampRxTrace(DataHeader& chunk, int worker_id, ChunkStatus s,
                  uint64_t t_start_us, uint64_t t_acquired_us) {
  if ABSL_PREDICT_TRUE (!chunk.trace.IsTraced()) return;
  chunk.trace.SetRx(worker_id, s, t_start_us, t_acquired_us,
                    util::MonoNowUs());
}
}  // namespace

bool Transfer::SendInfo(Channel* const channel, const PostInfoHeader& info,
                        absl::Span<const RequestInfo> reqs) {
  static_assert(assumptions::kChunkHeaderAndPayloadAreEncryptedOnWire);
  DCHECK(info.IsValid());
  DCHECK(!reqs.empty());

  // Step 1: build post info header and payload.
  const std::string header = HeaderUtil::Serialize(info);
  const std::string payload = HeaderUtil::Serialize(reqs);
  DCHECK(IsMatch(info,
                 ChunkPayloadView(reinterpret_cast<const Byte*>(payload.data()),
                                  payload.size())));
  IoVecCursorN<2> cursor({
      IoVec((void*)header.data(), header.size()),
      IoVec((void*)payload.data(), payload.size()),
  });

  // Step 2: send them out.
  const ssize_t len = channel->Write(cursor);
  return std::cmp_equal(len, header.size() + payload.size());
}

bool Transfer::SendChunk(Channel* const channel, const DataHeader& chunk,
                         const ChunkPayloadView payload) {
  static_assert(assumptions::kChunkHeaderAndPayloadAreEncryptedOnWire);
  DCHECK(IsMatch(chunk, payload));

  // Step 1: build data header and payload.
  const std::string header = HeaderUtil::Serialize(chunk);
  IoVecCursorN<2> cursor({
      IoVec((void*)header.data(), header.size()),
      IoVec((void*)payload.data(), payload.size()),
  });

  // Step 2: send them out.
  const ssize_t len = channel->Write(cursor);
  return std::cmp_equal(len, header.size() + payload.size());
}

bool Transfer::SendFailure(Channel* const channel,
                           const FailureHeader& failure) {
  static_assert(assumptions::kChunkHeaderAndPayloadAreEncryptedOnWire);
  DCHECK(failure.IsValid());

  // Step 1: build failure header.
  const std::string header = HeaderUtil::Serialize(failure);
  IoVecCursor cursor({IoVec((void*)header.data(), header.size())});

  // Step 2: send it out.
  const ssize_t len = channel->Write(cursor);
  if ABSL_PREDICT_FALSE (std::cmp_not_equal(len, header.size())) {
    LOG(WARNING) << "failed to send failure header: " << failure;
    return false;
  }
  return true;
}

bool Transfer::Recv(Channel* const channel, RequestTracker& outgoing,
                    RequestTracker& incoming, const int worker_id,
                    TraceRecorder& tracer) {
  static_assert(assumptions::kChunkHeaderAndPayloadAreEncryptedOnWire);
  const ChannelType t = channel->Type();
  if ABSL_PREDICT_TRUE (t.IsStreamChannel()) {
    return recvStream(channel, outgoing, incoming, worker_id, tracer);
  } else {
    DCHECK(t.IsMessageChannel());
    return recvMsg(channel, outgoing, incoming, worker_id, tracer);
  }
}

bool Transfer::deserialize(const Byte* buf, Header& header) {
  std::string_view s(reinterpret_cast<const char*>(buf), HeaderUtil::kSize);
  if (DataHeader chunk; HeaderUtil::Deserialize(s, chunk)) {
    header = chunk;
    return true;
  }
  if (PostInfoHeader info; HeaderUtil::Deserialize(s, info)) {
    header = info;
    return true;
  }
  if (FailureHeader failure; HeaderUtil::Deserialize(s, failure)) {
    header = failure;
    return true;
  }
  return false;
}

bool Transfer::sendAck(Channel* channel, DataHeader& chunk) {
  chunk.len = 0;
  DCHECK(chunk.IsAck());
  const std::string header = HeaderUtil::Serialize(chunk);
  IoVecCursorN<1> cursor({IoVec((void*)header.data(), header.size())});
  const ssize_t len = channel->Write(cursor);
  if ABSL_PREDICT_FALSE (std::cmp_not_equal(len, header.size())) {
    LOG(WARNING) << "failed to send ack: " << chunk;
    return false;
  }
  return true;
}

bool Transfer::recvStream(Channel* const channel, RequestTracker& outgoing,
                          RequestTracker& incoming, const int worker_id,
                          TraceRecorder& tracer) {
  DCHECK(channel->Type().IsStreamChannel());
  DCHECK(channel->Type().IsLosslessChannel());

  // Step 1: read 64-byte header.
  Byte buf[HeaderUtil::kSize];
  IoVecCursorN<1> cursor({IoVec(buf, sizeof(buf))});
  const ssize_t len = channel->Read(cursor);
  if ABSL_PREDICT_FALSE (std::cmp_not_equal(len, sizeof(buf))) {
    LOG(WARNING) << "failed to read header: " << len;
    return false;
  }

  // Step 2: deserialize header and dispatch by active type.
  Header header;
  if ABSL_PREDICT_FALSE (!deserialize(buf, header)) {
    LOG(WARNING) << "invalid header";
    return false;
  }
  if (auto* chunk = std::get_if<DataHeader>(&header)) {
    return recvDataStream(channel, *chunk, outgoing, incoming, worker_id,
                          tracer);
  }
  if (auto* failure = std::get_if<FailureHeader>(&header)) {
    if (!outgoing.Fail(failure->handle, Status::kFailure)) {
      incoming.Fail(failure->handle, Status::kFailure);
    }
    return true;
  }
  return recvPostInfoStream(channel, std::get<PostInfoHeader>(header),
                            incoming);
}

bool Transfer::recvPostInfoStream(Channel* const channel,
                                  const PostInfoHeader& info,
                                  RequestTracker& incoming) {
  const uint64_t start_us = util::MonoNowUs();
  std::string payload(info.len, '\0');
  IoVecCursorN<1> cursor({IoVec(payload.data(), info.len)});
  const ssize_t len = channel->Read(cursor);
  if ABSL_PREDICT_FALSE (std::cmp_not_equal(len, info.len)) {
    LOG(WARNING) << "failed to read post info payload: " << len;
    return false;
  }

  std::vector<RequestInfo> reqs;
  if ABSL_PREDICT_FALSE (!HeaderUtil::Deserialize(payload, reqs)) {
    LOG(WARNING) << "invalid post info payload";
    return false;
  }
  static_assert(
      assumptions::kPostInfoHeaderIsSentOnEveryChannelBeforeDataHeader);
  if ABSL_PREDICT_FALSE (!info.peer.HasNonzeroIpPort()) {
    LOG(WARNING) << "invalid peer endpoint in post info header: " << info;
    return false;
  }
  const Endpoint existing_peer = channel->GetPeer();
  if ABSL_PREDICT_FALSE (existing_peer.HasNonzeroIpPort() &&
                         existing_peer != info.peer) {
    LOG(WARNING) << "mismatched peer endpoint in post info header: " << info
                 << " vs channel peer: " << existing_peer;
    return false;
  }
  if (!incoming.Add(info.handle, reqs, start_us, info.metadata, info.peer)) {
    FailureHeader failure = {};
    failure.opcode = Opcode::kFailure;
    failure.handle = info.handle;
    failure.len = 0;
    SendFailure(channel, failure);
    return false;
  }
  channel->SetPeer(info.peer);
  return true;
}

bool Transfer::recvDataStream(Channel* const channel, DataHeader& chunk,
                              RequestTracker& outgoing,
                              RequestTracker& incoming, const int worker_id,
                              TraceRecorder& tracer) {
  // Step 1: process ack chunk.
  if (chunk.IsAck()) {
    static_assert(assumptions::kUseAckChunkToSignalChunkWriteCompletion);
    tracer.RecordTxAckRcvd(chunk);
    outgoing.Update(chunk.handle, chunk.reqid, chunk.index, worker_id);
    return true;
  }

  const bool is_traced = chunk.trace.IsTraced();
  const uint64_t t_start_us = is_traced ? util::MonoNowUs() : 0;

  // Step 2: find destination address and chunk tracker for incoming data chunk.
  // TODO: Relax the assumption that `PostInfoHeader` has already been processed
  // and registered in `incoming` before `DataHeader` chunks arrive.
  const Endpoint peer = channel->GetPeer();
  const size_t size = chunk.len;
  std::shared_ptr<ChunkTracker> tracker;
  Byte* const dst_addr = incoming.GetChunkAddr(
      chunk.handle, chunk.reqid, chunk.byte_offset, chunk.len, peer, &tracker);
  if ABSL_PREDICT_FALSE (dst_addr == nullptr || tracker == nullptr) {
    LOG(WARNING) << "unresolved address for data chunk: " << chunk;
    (void)drainStream(channel, size);
    return false;
  }

  // Step 3: process data chunk.
  static_assert(assumptions::kReceiverSideChunkWriteContentionIsVeryLow);
  static_assert(assumptions::kUseAckChunkToSignalChunkWriteCompletion);
  const chunk_t index = chunk.index;
  if ABSL_PREDICT_FALSE (!tracker->IsValidChunk(index)) {
    LOG(WARNING) << "invalid chunk index for data chunk: " << chunk;
    (void)drainStream(channel, size);
    return false;
  }
  const ChunkStatus s = tracker->Acquire(index);
  const uint64_t t_acquired_us = is_traced ? util::MonoNowUs() : 0;
  if ABSL_PREDICT_TRUE (s == ChunkStatus::kEmpty) {
    IoVecCursorN<1> cursor({IoVec(dst_addr, size)});
    const ssize_t len = channel->Read(cursor);
    const bool success = std::cmp_equal(len, size);
    // TODO: Call `sendAck` before `OnReqComplete` when evicting `PostTracker`
    // in `OnReqComplete`.
    if (tracker->Release(index, success)) {
      incoming.OnReqComplete(chunk.handle, peer);
    }
    if (!success) return false;
    StampRxTrace(chunk, worker_id, s, t_start_us, t_acquired_us);
    return sendAck(channel, chunk);
  } else {
    DCHECK(s == ChunkStatus::kDone || s == ChunkStatus::kBusy);
    const bool done = s == ChunkStatus::kDone;
    LOG(WARNING) << (done ? "done" : "busy") << " chunk #" << index.value();
    const bool drained = drainStream(channel, size);
    if (done) {
      StampRxTrace(chunk, worker_id, s, t_start_us, t_acquired_us);
    }
    const bool success = !done || sendAck(channel, chunk);
    if (!drained) {
      return false;
    }
    return success;
  }
}

bool Transfer::recvMsg(Channel* const channel, RequestTracker& outgoing,
                       RequestTracker& incoming, const int worker_id,
                       TraceRecorder& tracer) {
  DCHECK(channel->Type().IsMessageChannel());

  // Step 1: read packet.
  // TODO: `kTmpBufSize` (10 KiB) bounds the max number of `RequestInfo` entries
  // in a single message-channel `PostInfo` packet; revisit if UDP/message
  // channels need larger `PostInfo` payloads.
  Byte buf[kTmpBufSize];
  static_assert(HeaderUtil::kSize < kTmpBufSize);
  IoVecCursorN<1> cursor({IoVec(buf, kTmpBufSize)});
  const ssize_t len = channel->Read(cursor);
  if ABSL_PREDICT_FALSE (std::cmp_less(len, HeaderUtil::kSize)) {
    LOG(WARNING) << "failed to read header: " << len;
    return false;
  }

  // Step 2: deserialize header and dispatch by active type.
  Header header;
  if ABSL_PREDICT_FALSE (!deserialize(buf, header)) {
    LOG(WARNING) << "invalid header";
    return false;
  }
  const ChunkPayloadView payload(buf + HeaderUtil::kSize,
                                 len - HeaderUtil::kSize);
  if (auto* chunk = std::get_if<DataHeader>(&header)) {
    return recvDataMsg(channel, *chunk, payload, outgoing, incoming, worker_id,
                       tracer);
  }
  if (auto* failure = std::get_if<FailureHeader>(&header)) {
    if (!outgoing.Fail(failure->handle, Status::kFailure)) {
      incoming.Fail(failure->handle, Status::kFailure);
    }
    return true;
  }
  return recvPostInfoMsg(channel, std::get<PostInfoHeader>(header), payload,
                         incoming);
}

bool Transfer::recvPostInfoMsg(Channel* const channel,
                               const PostInfoHeader& info,
                               const ChunkPayloadView payload,
                               RequestTracker& incoming) {
  const uint64_t start_us = util::MonoNowUs();
  if ABSL_PREDICT_FALSE (!IsMatch(info, payload)) {
    LOG(WARNING) << "mismatched post info header: " << info
                 << " vs payload size: " << payload.size();
    return false;
  }

  std::string_view s(reinterpret_cast<const char*>(payload.data()),
                     payload.size());
  std::vector<RequestInfo> reqs;
  if ABSL_PREDICT_FALSE (!HeaderUtil::Deserialize(s, reqs)) {
    LOG(WARNING) << "invalid post info payload";
    return false;
  }
  static_assert(
      assumptions::kPostInfoHeaderIsSentOnEveryChannelBeforeDataHeader);
  if ABSL_PREDICT_FALSE (!info.peer.HasNonzeroIpPort()) {
    LOG(WARNING) << "invalid peer endpoint in post info header: " << info;
    return false;
  }
  const Endpoint existing_peer = channel->GetPeer();
  if ABSL_PREDICT_FALSE (existing_peer.HasNonzeroIpPort() &&
                         existing_peer != info.peer) {
    LOG(WARNING) << "mismatched peer endpoint in post info header: " << info
                 << " vs channel peer: " << existing_peer;
    return false;
  }
  if (!incoming.Add(info.handle, reqs, start_us, info.metadata, info.peer)) {
    FailureHeader failure = {};
    failure.opcode = Opcode::kFailure;
    failure.handle = info.handle;
    failure.len = 0;
    SendFailure(channel, failure);
    return false;
  }
  channel->SetPeer(info.peer);
  return true;
}

bool Transfer::recvDataMsg(Channel* const channel, DataHeader& chunk,
                           const ChunkPayloadView payload,
                           RequestTracker& outgoing, RequestTracker& incoming,
                           const int worker_id, TraceRecorder& tracer) {
  if ABSL_PREDICT_FALSE (!IsMatch(chunk, payload)) {
    LOG(WARNING) << "mismatched data header: " << chunk
                 << " vs payload size: " << payload.size();
    return false;
  }

  // Step 1: process ack chunk.
  if (chunk.IsAck()) {
    static_assert(assumptions::kUseAckChunkToSignalChunkWriteCompletion);
    tracer.RecordTxAckRcvd(chunk);
    outgoing.Update(chunk.handle, chunk.reqid, chunk.index, worker_id);
    return true;
  }

  const bool is_traced = chunk.trace.IsTraced();
  const uint64_t t_start_us = is_traced ? util::MonoNowUs() : 0;

  // Step 2: find destination address and chunk tracker for incoming data chunk.
  // TODO: Relax the assumption that `PostInfoHeader` has already been processed
  // and registered in `incoming` before `DataHeader` chunks arrive.
  const Endpoint peer = channel->GetPeer();
  std::shared_ptr<ChunkTracker> tracker;
  Byte* const dst_addr = incoming.GetChunkAddr(
      chunk.handle, chunk.reqid, chunk.byte_offset, chunk.len, peer, &tracker);
  if ABSL_PREDICT_FALSE (dst_addr == nullptr || tracker == nullptr) {
    LOG(WARNING) << "unresolved address for data chunk: " << chunk;
    return false;
  }

  // Step 3: process data chunk.
  static_assert(assumptions::kReceiverSideChunkWriteContentionIsVeryLow);
  static_assert(assumptions::kUseAckChunkToSignalChunkWriteCompletion);
  const chunk_t index = chunk.index;
  if ABSL_PREDICT_FALSE (!tracker->IsValidChunk(index)) {
    LOG(WARNING) << "invalid chunk index for data chunk: " << chunk;
    return false;
  }
  const ChunkStatus s = tracker->Acquire(index);
  const uint64_t t_acquired_us = is_traced ? util::MonoNowUs() : 0;
  switch (s) {
    case ChunkStatus::kEmpty:
      std::memcpy(dst_addr, payload.data(), payload.size());
      // TODO: Call `sendAck` before `OnReqComplete` when evicting `PostTracker`
      // in `OnReqComplete`.
      if (tracker->Release(index, true)) {
        incoming.OnReqComplete(chunk.handle, peer);
      }
      StampRxTrace(chunk, worker_id, s, t_start_us, t_acquired_us);
      return sendAck(channel, chunk);
    case ChunkStatus::kDone:
      LOG(WARNING) << "done chunk #" << index.value();
      StampRxTrace(chunk, worker_id, s, t_start_us, t_acquired_us);
      return sendAck(channel, chunk);
    case ChunkStatus::kBusy:
      LOG(WARNING) << "busy chunk #" << index.value();
      return true;
  }
}

bool Transfer::drainStream(Channel* const channel, const uint32_t chunk_size) {
  LOG(WARNING) << "draining chunk size " << chunk_size;
  Byte buf[kTmpBufSize];
  size_t left = chunk_size;
  while (left > 0) {
    const size_t size = std::min(left, kTmpBufSize);
    IoVecCursorN<1> cursor({IoVec(buf, size)});
    const ssize_t len = channel->Read(cursor);
    if (std::cmp_not_equal(len, size)) return false;
    left -= size;
  }
  return left == 0;
}

}  // namespace peregrine::internal
