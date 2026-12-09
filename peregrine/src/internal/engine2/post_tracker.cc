#include "peregrine/src/internal/engine2/post_tracker.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/clock.h"

namespace peregrine::internal::engine2 {
namespace {

constexpr size_t kMaxFailedResponders = 256;
constexpr uint32_t kBitsPerWord = 64;

bool IsValidBufferRange(const Byte* const buf, const uint64_t len) {
  const uintptr_t base = reinterpret_cast<uintptr_t>(buf);
  return base != 0 && base <= std::numeric_limits<uintptr_t>::max() - len;
}

size_t NumBitsetWords(const uint32_t total_chunks) {
  return static_cast<size_t>((uint64_t{total_chunks} + kBitsPerWord - 1) /
                             kBitsPerWord);
}

const PostTracker::PostState::Req* FindReq(const PostTracker::PostState& post,
                                           const ReqId reqid) {
  const uint32_t id = reqid.value();
  if (ABSL_PREDICT_FALSE(id == 0 || id > post.reqs.size())) return nullptr;
  return &post.reqs[id - 1];
}

// Validates wire descriptors (uniform op, dense 1-based request IDs, chunk
// geometry, and no chunk overflow) before taking locks or calling user
// callbacks.
bool ValidateResponderReqs(const absl::Span<const RequestInfo> reqs,
                           Op* const op_out, uint32_t* const total_chunks_out) {
  const Op op = reqs[0].op;
  if (ABSL_PREDICT_FALSE(op != Op::kWrite && op != Op::kRead)) return false;

  uint64_t total_chunks = 0;
  for (size_t i = 0; i < reqs.size(); ++i) {
    const RequestInfo& req = reqs[i];
    if (ABSL_PREDICT_FALSE(!req.IsValid() || req.op != op ||
                           req.reqid.value() != i + 1)) {
      return false;
    }
    if (ABSL_PREDICT_FALSE(req.nchunks != ChunkCount(req.total_len))) {
      return false;
    }
    total_chunks += req.nchunks;
    if (ABSL_PREDICT_FALSE(total_chunks >
                           std::numeric_limits<uint32_t>::max())) {
      return false;
    }
  }
  *op_out = op;
  *total_chunks_out = static_cast<uint32_t>(total_chunks);
  return true;
}

std::vector<Metadata> CollectReqMetadata(
    const absl::Span<const RequestInfo> reqs) {
  std::vector<Metadata> metas;
  metas.reserve(reqs.size());
  for (const RequestInfo& req : reqs) metas.push_back(req.metadata);
  return metas;
}

absl::Span<Byte> ResolveCheckedBuffer(const ResolveAddrCallback& resolve_cb,
                                      const Metadata& metadata,
                                      const RequestInfo& req) {
  const absl::Span<Byte> buf = resolve_cb(metadata, req.metadata);
  const uint64_t extent = req.recipe.BufferExtent(req.total_len);
  if (ABSL_PREDICT_FALSE(extent == 0 || extent > buf.size() ||
                         !IsValidBufferRange(buf.data(), buf.size()))) {
    return {};
  }
  return buf;
}

// Checks exact contiguous chunk geometry against a request whose buffer range
// was already overflow-validated at registration time.
bool IsValidRxChunk(const PostTracker::PostState::Req& req,
                    const DataHeader& chunk) {
  const uint32_t idx = chunk.index.value();
  if (ABSL_PREDICT_FALSE(idx >= req.nchunks || req.rx_buf == nullptr)) {
    return false;
  }
  const uint64_t expected_offset = uint64_t{idx} * kChunkSize;
  if (ABSL_PREDICT_FALSE(chunk.byte_offset != expected_offset ||
                         expected_offset >= req.total_len)) {
    return false;
  }
  const uint64_t expected_len =
      std::min<uint64_t>(kChunkSize, req.total_len - expected_offset);
  return chunk.len == expected_len;
}

}  // namespace

PostTracker::PostState::~PostState() {
  // Only deliver completion if the post reached a terminal state; non-terminal
  // teardown (e.g., AddInitiator validation failure or engine shutdown) drops
  // silently without firing user callbacks.
  if (terminal_status != Status::kInProgress && on_done != nullptr) {
    std::move(on_done)(terminal_status);
  }
}

PostTracker::PostTracker(EngineMetrics& metrics, TraceRecorder& tracer,
                         RecvPostCallback recv_cb,
                         ResolveAddrCallback resolve_cb)
    : metrics_(metrics),
      tracer_(tracer),
      recv_cb_(std::move(recv_cb)),
      resolve_cb_(std::move(resolve_cb)) {}

absl::StatusOr<std::shared_ptr<PostTracker::PostState>>
PostTracker::AddInitiator(const Handle handle, const PeerId& peer,
                          const absl::Span<const Request> reqs,
                          const absl::Span<const RequestInfo> req_infos,
                          OnDone on_complete, const uint64_t start_mono_us,
                          const TraceContext& trace_ctx) {
  // 1. Validate handle, peer, batch shape, and op.
  if (ABSL_PREDICT_FALSE(handle == kInvalidHandle)) {
    return absl::InvalidArgumentError("invalid handle");
  }
  if (ABSL_PREDICT_FALSE(!peer.HasNonzeroIpPort())) {
    return absl::InvalidArgumentError("invalid peer endpoint");
  }
  if (ABSL_PREDICT_FALSE(reqs.empty() || reqs.size() != req_infos.size())) {
    return absl::InvalidArgumentError("requests and descriptors must match");
  }
  const Op op = reqs[0].op;
  if (ABSL_PREDICT_FALSE(op != Op::kWrite && op != Op::kRead)) {
    return absl::InvalidArgumentError("unsupported op");
  }

  // 2. Build per-request chunk state before publishing into the table.
  auto post = std::make_shared<PostState>();
  post->handle = handle;
  post->peer = peer;
  post->op = op;
  post->is_initiator = true;
  post->start_mono_us = start_mono_us;
  post->trace_ctx = trace_ctx;
  post->reqs.reserve(req_infos.size());

  uint64_t total_chunks = 0;
  for (size_t i = 0; i < req_infos.size(); ++i) {
    const Request& req = reqs[i];
    const RequestInfo& info = req_infos[i];
    if (ABSL_PREDICT_FALSE(!req.IsValid() || req.op != op || info.op != op ||
                           !info.IsValid() || info.total_len != req.len ||
                           info.reqid.value() != i + 1)) {
      return absl::InvalidArgumentError("invalid request descriptor");
    }
    if (ABSL_PREDICT_FALSE(info.nchunks != ChunkCount(info.total_len))) {
      return absl::InvalidArgumentError("chunk count mismatch");
    }
    if (ABSL_PREDICT_FALSE(!IsValidBufferRange(req.laddr, info.total_len))) {
      return absl::InvalidArgumentError("invalid request buffer range");
    }
    const uint32_t chunk_base = static_cast<uint32_t>(total_chunks);
    total_chunks += info.nchunks;
    if (ABSL_PREDICT_FALSE(total_chunks >
                           std::numeric_limits<uint32_t>::max())) {
      return absl::InvalidArgumentError("chunk count overflow");
    }
    post->reqs.push_back(PostState::Req{
        .rx_buf = op == Op::kRead ? req.laddr : nullptr,
        .total_len = info.total_len,
        .chunk_base = chunk_base,
        .nchunks = info.nchunks,
    });
  }

  // Initialize RX chunk states for reads, or a TX ACK bitset (plus per-request
  // remaining counts when traced) for writes.
  {
    absl::MutexLock post_lock(post->mu);
    post->on_done = std::move(on_complete);
    post->remaining_chunks = static_cast<uint32_t>(total_chunks);
    if (op == Op::kRead) {
      post->rx_chunks.assign(post->remaining_chunks, ChunkState::kEmpty);
    } else {
      post->tx_acked_bits.assign(NumBitsetWords(post->remaining_chunks), 0);
      if (ABSL_PREDICT_FALSE(trace_ctx.is_traced)) {
        post->tx_req_remaining.reserve(post->reqs.size());
        for (const PostState::Req& req : post->reqs) {
          post->tx_req_remaining.push_back(req.nchunks);
        }
      }
    }
  }

  // 3. Publish into `initiator_posts_`.
  {
    absl::MutexLock lock(initiator_mu_);
    if (ABSL_PREDICT_FALSE(
            !initiator_posts_.try_emplace(handle, post).second)) {
      return absl::AlreadyExistsError("handle already active");
    }
  }
  return post;
}

PostTracker::ResponderStatus PostTracker::LookupResponder(
    const PeerId& peer, const Handle handle) const {
  if (ABSL_PREDICT_FALSE(!peer.HasNonzeroIpPort() ||
                         handle == kInvalidHandle)) {
    return ResponderStatus::kUnknown;
  }
  const ResponderKey key{peer, handle};
  absl::ReaderMutexLock lock(responder_mu_);
  if (responder_posts_.contains(key)) return ResponderStatus::kRegistered;
  if (failed_responders_.contains(key)) return ResponderStatus::kFailed;
  return ResponderStatus::kUnknown;
}

PostTracker::ResponderResult PostTracker::AddResponder(
    const PeerId& peer, const Handle handle,
    const absl::Span<const RequestInfo> reqs, const Metadata& metadata,
    const uint64_t start_us) {
  // 1. Validate wire descriptors before taking locks or calling user callbacks.
  if (ABSL_PREDICT_FALSE(!peer.HasNonzeroIpPort() || handle == kInvalidHandle ||
                         reqs.empty())) {
    return {};
  }
  Op op = Op::kWrite;
  uint32_t total_chunks = 0;
  if (ABSL_PREDICT_FALSE(!ValidateResponderReqs(reqs, &op, &total_chunks))) {
    return {};
  }

  // 2. Deduplicate, resolve buffers, and register under the responder lock.
  const ResponderKey key{peer, handle};
  std::optional<ReadReply> read_reply;
  bool notify_failure = false;
  {
    absl::MutexLock lock(responder_mu_);
    if (responder_posts_.contains(key)) return {.accepted = true};
    if (failed_responders_.contains(key)) return {};

    bool ok = false;
    std::shared_ptr<PostState> post;
    if (resolve_cb_ != nullptr) {
      post = std::make_shared<PostState>();
      post->handle = handle;
      post->peer = peer;
      post->op = op;
      post->start_mono_us = op == Op::kWrite ? start_us : 0;
      post->reqs.reserve(reqs.size());

      if (op == Op::kWrite) {
        ok = addResponderWrite(*post, metadata, reqs);
      } else {
        read_reply.emplace();
        ok = addResponderRead(*post, metadata, reqs, *read_reply);
        if (ok) {
          read_reply->state = post;
        } else {
          read_reply.reset();
        }
      }
      if (ok) {
        // Initialize RX chunk states for writes, or a TX ACK bitset for reads.
        absl::MutexLock post_lock(post->mu);
        post->remaining_chunks = total_chunks;
        if (op == Op::kWrite) {
          post->rx_chunks.assign(total_chunks, ChunkState::kEmpty);
        } else {
          post->tx_acked_bits.assign(NumBitsetWords(total_chunks), 0);
        }
        if (recv_cb_ != nullptr) {
          post->on_done = [this, metadata,
                           req_metas = CollectReqMetadata(reqs)](Status s) {
            recv_cb_(s, metadata, req_metas);
          };
        }
      }
    }

    if (ABSL_PREDICT_TRUE(ok)) {
      responder_posts_.emplace(key, std::move(post));
    } else {
      if (failed_responders_.size() >= kMaxFailedResponders) {
        failed_responders_.clear();
      }
      failed_responders_.insert(key);
      notify_failure = true;
    }
  }

  // 3. Notify failure outside all locks, or return the accepted result.
  if (notify_failure) {
    if (recv_cb_ != nullptr) {
      recv_cb_(Status::kFailure, metadata, CollectReqMetadata(reqs));
    }
    return {};
  }
  return {.accepted = true, .read_reply = std::move(read_reply)};
}

PostTracker::ChunkState PostTracker::AcquireRxChunk(
    const PeerId& peer, const DataHeader& chunk,
    std::shared_ptr<PostState>* const post_out, Byte** const dst_out) {
  if (post_out != nullptr) *post_out = nullptr;
  if (dst_out != nullptr) *dst_out = nullptr;
  if (ABSL_PREDICT_FALSE(chunk.len == 0)) return ChunkState::kInvalid;

  std::shared_ptr<PostState> post =
      chunk.IsReadData() ? findInitiator(peer, chunk.handle, Op::kRead)
                         : findResponder(peer, chunk.handle, Op::kWrite);
  if (post == nullptr) return ChunkState::kInvalid;

  const PostState::Req* const req = FindReq(*post, chunk.reqid);
  if (ABSL_PREDICT_FALSE(req == nullptr || !IsValidRxChunk(*req, chunk))) {
    return ChunkState::kInvalid;
  }
  const uint32_t flat_idx = req->chunk_base + chunk.index.value();

  {
    absl::MutexLock post_lock(post->mu);
    if (ABSL_PREDICT_FALSE(post->terminal_status != Status::kInProgress)) {
      return ChunkState::kInvalid;
    }
    ChunkState& slot = post->rx_chunks[flat_idx];
    if (ABSL_PREDICT_FALSE(slot != ChunkState::kEmpty)) return slot;

    slot = ChunkState::kBusy;
    if (dst_out != nullptr) *dst_out = req->rx_buf + chunk.byte_offset;
  }
  if (post_out != nullptr) *post_out = std::move(post);
  return ChunkState::kEmpty;
}

void PostTracker::ReleaseRxChunk(const DataHeader& chunk,
                                 std::shared_ptr<PostState> post,
                                 const bool success) {
  if (ABSL_PREDICT_FALSE(post == nullptr)) return;

  const PostState::Req* const req = FindReq(*post, chunk.reqid);
  DCHECK(req != nullptr);
  if (ABSL_PREDICT_FALSE(req == nullptr)) return;
  const uint32_t idx = chunk.index.value();
  DCHECK_LT(idx, req->nchunks);
  const uint32_t flat_idx = req->chunk_base + idx;

  // 1. Update chunk/post progress.
  bool post_completed = false;
  {
    absl::MutexLock post_lock(post->mu);
    DCHECK_LT(flat_idx, post->rx_chunks.size());
    DCHECK_EQ(post->rx_chunks[flat_idx], ChunkState::kBusy);

    if (success) {
      post->rx_chunks[flat_idx] = ChunkState::kDone;
      DCHECK_GT(post->remaining_chunks, 0);
      if (--post->remaining_chunks == 0 &&
          post->terminal_status == Status::kInProgress) {
        post->terminal_status = Status::kSuccess;
        post_completed = true;
      }
    } else {
      post->rx_chunks[flat_idx] = ChunkState::kEmpty;
    }
  }

  // 2. Record latency and evict while local `post` keeps ~PostState() deferred.
  if (post_completed) {
    if (post->start_mono_us != 0) {
      const uint64_t dur = util::MonoNowUs() - post->start_mono_us;
      auto& hist = post->is_initiator ? metrics_.read.e2e_latency_us
                                      : metrics_.recv_post_latency_us;
      hist.Record(dur);
    }
    evictIfMatch(post);
  }
}

bool PostTracker::AckTxChunk(const PeerId& peer, const DataHeader& chunk,
                             const int worker_id) {
  // 1. Route directly by opcode to the matching role table.
  std::shared_ptr<PostState> post =
      chunk.IsReadData() ? findResponder(peer, chunk.handle, Op::kRead)
                         : findInitiator(peer, chunk.handle, Op::kWrite);
  if (post == nullptr) return false;

  const PostState::Req* const req = FindReq(*post, chunk.reqid);
  const uint32_t idx = chunk.index.value();
  if (ABSL_PREDICT_FALSE(req == nullptr || idx >= req->nchunks)) return false;
  const uint32_t flat_idx = req->chunk_base + idx;
  const size_t word = flat_idx / kBitsPerWord;
  const uint64_t mask = uint64_t{1} << (flat_idx % kBitsPerWord);

  bool req_done = false;
  bool post_completed = false;
  {
    absl::MutexLock post_lock(post->mu);
    if (ABSL_PREDICT_FALSE(post->terminal_status != Status::kInProgress ||
                           post->remaining_chunks == 0)) {
      return false;
    }
    // Duplicate ACK.
    if ((post->tx_acked_bits[word] & mask) != 0) return false;

    post->tx_acked_bits[word] |= mask;
    // Non-empty only for traced initiator writes.
    if (!post->tx_req_remaining.empty()) {
      const uint32_t req_idx = chunk.reqid.value() - 1;
      DCHECK_GT(post->tx_req_remaining[req_idx], 0);
      req_done = (--post->tx_req_remaining[req_idx] == 0);
    }
    DCHECK_GT(post->remaining_chunks, 0);
    if (--post->remaining_chunks == 0) {
      post->terminal_status = Status::kSuccess;
      post_completed = true;
    }
  }

  // 2. Record traces/latency and evict while local `post` keeps ~PostState()
  // deferred until after these finish.
  if (req_done && post->is_initiator) {
    tracer_.RecordRequestDone(post->trace_ctx, post->handle, chunk.reqid,
                              chunk.index, worker_id);
  }
  if (post_completed) {
    if (post->is_initiator) {
      tracer_.RecordAllRequestsDone(post->trace_ctx, post->handle, chunk.reqid,
                                    chunk.index, worker_id);
      if (post->start_mono_us != 0) {
        metrics_.write.e2e_latency_us.Record(util::MonoNowUs() -
                                             post->start_mono_us);
      }
    }
    evictIfMatch(post);
  }
  return post_completed;
}

bool PostTracker::Fail(const PeerId& peer, const Handle handle,
                       const bool is_initiator) {
  // 1. Locate and evict the target post from its role table. Declared before
  // locks so ~PostState() always runs after every mutex is released.
  std::shared_ptr<PostState> post;
  if (is_initiator) {
    absl::MutexLock lock(initiator_mu_);
    const auto it = initiator_posts_.find(handle);
    if (it == initiator_posts_.end() || it->second->peer != peer) return false;
    post = std::move(it->second);
    initiator_posts_.erase(it);
  } else {
    absl::MutexLock lock(responder_mu_);
    const auto it = responder_posts_.find({peer, handle});
    if (it == responder_posts_.end()) return false;
    post = std::move(it->second);
    responder_posts_.erase(it);
  }

  // 2. Mark failed once and bump initiator error metrics.
  {
    absl::MutexLock post_lock(post->mu);
    if (post->terminal_status != Status::kInProgress) return false;
    post->terminal_status = Status::kFailure;
    if (post->is_initiator) {
      auto& op_metrics =
          post->op == Op::kWrite ? metrics_.write : metrics_.read;
      op_metrics.errors.Add(1);
    }
  }
  return true;
}

bool PostTracker::addResponderWrite(PostState& post, const Metadata& metadata,
                                    const absl::Span<const RequestInfo> reqs) {
  uint32_t chunk_base = 0;
  for (const RequestInfo& req : reqs) {
    const absl::Span<Byte> buf =
        ResolveCheckedBuffer(resolve_cb_, metadata, req);
    if (ABSL_PREDICT_FALSE(buf.empty())) return false;
    post.reqs.push_back(PostState::Req{
        .rx_buf = buf.data(),
        .total_len = req.total_len,
        .chunk_base = chunk_base,
        .nchunks = req.nchunks,
    });
    chunk_base += req.nchunks;
  }
  return true;
}

bool PostTracker::addResponderRead(PostState& post, const Metadata& metadata,
                                   const absl::Span<const RequestInfo> reqs,
                                   ReadReply& reply) {
  reply.reqs.reserve(reqs.size());
  reply.req_infos.reserve(reqs.size());
  uint32_t chunk_base = 0;
  for (const RequestInfo& req : reqs) {
    const absl::Span<Byte> buf =
        ResolveCheckedBuffer(resolve_cb_, metadata, req);
    if (ABSL_PREDICT_FALSE(buf.empty())) return false;
    // Outgoing read reply: the tracker only tracks ACKs, while the resolved
    // source buffer is placed into the reply request below for transmission.
    post.reqs.push_back(PostState::Req{
        .rx_buf = nullptr,
        .total_len = req.total_len,
        .chunk_base = chunk_base,
        .nchunks = req.nchunks,
    });
    chunk_base += req.nchunks;
    reply.reqs.push_back(Request{
        .op = Op::kWrite,
        .laddr = buf.data(),
        .raddr = nullptr,
        .len = req.total_len,
        .metadata = req.metadata,
    });
    RequestInfo reply_info = req;
    reply_info.op = Op::kWrite;
    reply_info.raddr = addr_t(0);
    reply.req_infos.push_back(reply_info);
  }
  return true;
}

std::shared_ptr<PostTracker::PostState> PostTracker::findInitiator(
    const PeerId& peer, const Handle handle, const Op op) {
  absl::ReaderMutexLock lock(initiator_mu_);
  const auto it = initiator_posts_.find(handle);
  if (it != initiator_posts_.end() && it->second->peer == peer &&
      it->second->op == op) {
    return it->second;
  }
  return nullptr;
}

std::shared_ptr<PostTracker::PostState> PostTracker::findResponder(
    const PeerId& peer, const Handle handle, const Op op) {
  absl::ReaderMutexLock lock(responder_mu_);
  const auto it = responder_posts_.find({peer, handle});
  if (it != responder_posts_.end() && it->second->op == op) {
    return it->second;
  }
  return nullptr;
}

void PostTracker::evictIfMatch(const std::shared_ptr<PostState>& post) {
  if (post->is_initiator) {
    absl::MutexLock lock(initiator_mu_);
    if (const auto it = initiator_posts_.find(post->handle);
        it != initiator_posts_.end() && it->second == post) {
      initiator_posts_.erase(it);
    }
  } else {
    absl::MutexLock lock(responder_mu_);
    if (const auto it = responder_posts_.find({post->peer, post->handle});
        it != responder_posts_.end() && it->second == post) {
      responder_posts_.erase(it);
    }
  }
}

}  // namespace peregrine::internal::engine2
