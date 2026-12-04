#include "peregrine/src/internal/engine2/post_tracker.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/random/random.h"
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
#include "peregrine/src/util/util.h"

namespace peregrine::internal::engine2 {
namespace {

constexpr int kMaxHandleAttempts = 16;
constexpr size_t kMaxFailedResponders = 256;

Handle::ValueType RandomStartHandle() {
  absl::BitGen bitgen;
  return util::Random<Handle::ValueType>(bitgen);
}

Handle GenNextHandle(std::atomic<Handle::ValueType>& next_handle) {
  Handle::ValueType h = next_handle.fetch_add(1, std::memory_order_relaxed) + 1;
  if (ABSL_PREDICT_FALSE(h == kInvalidHandle.value())) {
    h = next_handle.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  return Handle(h);
}

uint64_t ExpectedChunkCount(const uint64_t total_len) {
  return (total_len - 1) / kChunkSize + 1;
}

bool IsValidBufferRange(const Byte* const buf, const uint64_t len) {
  const uintptr_t base = reinterpret_cast<uintptr_t>(buf);
  return base != 0 && base <= std::numeric_limits<uintptr_t>::max() - len;
}

PostTracker::PostState::Req MakeReqState(Byte* const buf,
                                         const RequestInfo& info) {
  return {
      .buf = buf,
      .total_len = info.total_len,
      .remaining = info.nchunks,
      .chunks = std::vector<PostTracker::ChunkState>(
          info.nchunks, PostTracker::ChunkState::kEmpty),
  };
}

// Extracts any deliverable callback once the post is terminal and unpinned.
PostTracker::OnDone TakeReadyCallbackLocked(PostTracker::PostState& post,
                                            Status* const status_out)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(post.mu) {
  if (post.active_pins > 0) return nullptr;
  if (!post.failed && post.remaining_chunks > 0) return nullptr;
  if (status_out != nullptr) {
    *status_out = post.failed ? Status::kFailure : Status::kSuccess;
  }
  return std::move(post.on_done);
}

// Validates wire descriptors (uniform op, chunk geometry, no chunk overflow,
// and unique request IDs) before taking locks or calling user callbacks.
bool ValidateResponderReqs(const absl::Span<const RequestInfo> reqs,
                           Op* const op_out, uint32_t* const total_chunks_out) {
  constexpr size_t kLinearDedupLimit = 8;
  const Op op = reqs[0].op;
  if (ABSL_PREDICT_FALSE(op != Op::kWrite && op != Op::kRead)) return false;

  uint64_t total_chunks = 0;
  absl::flat_hash_set<ReqId> seen_reqids;
  if (reqs.size() > kLinearDedupLimit) seen_reqids.reserve(reqs.size());
  for (size_t i = 0; i < reqs.size(); ++i) {
    const RequestInfo& req = reqs[i];
    if (ABSL_PREDICT_FALSE(!req.IsValid() || req.op != op)) return false;
    if (ABSL_PREDICT_FALSE(req.nchunks != ExpectedChunkCount(req.total_len))) {
      return false;
    }
    total_chunks += req.nchunks;
    if (ABSL_PREDICT_FALSE(total_chunks >
                           std::numeric_limits<uint32_t>::max())) {
      return false;
    }
    if (reqs.size() > kLinearDedupLimit) {
      if (ABSL_PREDICT_FALSE(!seen_reqids.insert(req.reqid).second)) {
        return false;
      }
    } else {
      for (size_t j = 0; j < i; ++j) {
        if (ABSL_PREDICT_FALSE(reqs[j].reqid == req.reqid)) return false;
      }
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

// Resolves local buffers for a responder post, initializes its chunk state and
// completion callback, and builds write-reply descriptors for remote reads.
bool ResolveResponderPost(const ResolveAddrCallback& resolve_cb,
                          const RecvPostCallback* const recv_cb,
                          const Metadata& metadata,
                          const absl::Span<const RequestInfo> reqs,
                          const uint32_t total_chunks,
                          PostTracker::PostState& post,
                          std::vector<Request>& reply_reqs,
                          std::vector<RequestInfo>& reply_infos) {
  if (post.op == Op::kRead) {
    reply_reqs.reserve(reqs.size());
    reply_infos.reserve(reqs.size());
  }

  absl::MutexLock post_lock(post.mu);
  post.remaining_chunks = total_chunks;
  // Pre-pin remote reads before publishing so forged ACKs cannot fire
  // completion before TX submission adopts the pin.
  if (post.op == Op::kRead) post.active_pins = 1;
  post.reqs.reserve(reqs.size());

  for (const RequestInfo& req : reqs) {
    const absl::Span<Byte> buf = resolve_cb(metadata, req.metadata);
    const uint64_t extent = req.recipe.BufferExtent(req.total_len);
    if (ABSL_PREDICT_FALSE(extent == 0 || extent > buf.size() ||
                           !IsValidBufferRange(buf.data(), buf.size()))) {
      return false;
    }
    post.reqs.emplace(req.reqid,
                      MakeReqState(post.op == Op::kWrite ? buf.data() : nullptr,
                                   req));
    if (post.op == Op::kRead) {
      reply_reqs.push_back(Request{
          .op = Op::kWrite,
          .laddr = buf.data(),
          .raddr = nullptr,
          .len = req.total_len,
          .metadata = req.metadata,
      });
      RequestInfo reply_info = req;
      reply_info.op = Op::kWrite;
      reply_info.raddr = addr_t(0);
      reply_infos.push_back(reply_info);
    }
  }
  if (recv_cb != nullptr) {
    post.on_done = [recv_cb, metadata,
                    req_metas = CollectReqMetadata(reqs)](Status s) {
      (*recv_cb)(s, metadata, req_metas);
    };
  }
  return true;
}

// Checks exact contiguous chunk geometry against a request whose buffer range
// was already overflow-validated at registration time.
bool IsValidRxChunk(const PostTracker::PostState::Req& req,
                    const DataHeader& chunk) {
  const uint32_t idx = chunk.index.value();
  if (ABSL_PREDICT_FALSE(idx >= req.chunks.size() || req.buf == nullptr)) {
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

PostTracker::PostTracker(EngineMetrics& metrics, TraceRecorder& tracer,
                         RecvPostCallback recv_cb,
                         ResolveAddrCallback resolve_cb,
                         OnRecvRead on_recv_read)
    : metrics_(metrics),
      tracer_(tracer),
      recv_cb_(std::move(recv_cb)),
      resolve_cb_(std::move(resolve_cb)),
      on_recv_read_(std::move(on_recv_read)),
      next_handle_(RandomStartHandle()) {}

absl::StatusOr<std::shared_ptr<PostTracker::PostState>>
PostTracker::AddInitiator(const PeerId& peer,
                          const absl::Span<const Request> reqs,
                          const absl::Span<const RequestInfo> req_infos,
                          OnDone on_complete, const uint64_t start_mono_us,
                          const TraceContext& trace_ctx) {
  // 1. Validate peer, batch shape, and op.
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

  // 2. Build per-request chunk state and pre-pin before table insertion.
  auto post = std::make_shared<PostState>();
  post->peer = peer;
  post->op = op;
  post->is_initiator = true;
  post->polled = (on_complete == nullptr);
  post->start_mono_us = start_mono_us;
  post->trace_ctx = trace_ctx;

  {
    absl::MutexLock post_lock(post->mu);
    post->on_done = std::move(on_complete);

    uint64_t total_chunks = 0;
    post->reqs.reserve(req_infos.size());
    for (size_t i = 0; i < req_infos.size(); ++i) {
      const Request& req = reqs[i];
      const RequestInfo& info = req_infos[i];
      if (ABSL_PREDICT_FALSE(!req.IsValid() || req.op != op || info.op != op ||
                             !info.IsValid() || info.total_len != req.len)) {
        return absl::InvalidArgumentError("invalid request descriptor");
      }
      if (ABSL_PREDICT_FALSE(info.nchunks !=
                             ExpectedChunkCount(info.total_len))) {
        return absl::InvalidArgumentError("chunk count mismatch");
      }
      if (ABSL_PREDICT_FALSE(!IsValidBufferRange(req.laddr, info.total_len))) {
        return absl::InvalidArgumentError("invalid request buffer range");
      }
      total_chunks += info.nchunks;
      if (ABSL_PREDICT_FALSE(total_chunks >
                             std::numeric_limits<uint32_t>::max())) {
        return absl::InvalidArgumentError("chunk count overflow");
      }
      if (ABSL_PREDICT_FALSE(
              !post->reqs
                   .try_emplace(
                       info.reqid,
                       MakeReqState(op == Op::kRead ? req.laddr : nullptr,
                                    info))
                   .second)) {
        return absl::InvalidArgumentError("duplicate request id");
      }
    }
    post->remaining_chunks = static_cast<uint32_t>(total_chunks);
    // Pre-pin before publishing so a concurrent wire event cannot finalize the
    // post before TX submission adopts the pin.
    post->active_pins = 1;
  }

  // 3. Allocate a unique handle and publish into the initiator table.
  absl::MutexLock lock(initiator_mu_);
  for (int attempt = 0; attempt < kMaxHandleAttempts; ++attempt) {
    post->handle = GenNextHandle(next_handle_);
    if (initiator_posts_.try_emplace(post->handle, post).second) return post;
  }
  return absl::ResourceExhaustedError("failed to allocate unique handle");
}

absl::StatusOr<Status> PostTracker::Poll(const Handle handle) {
  Status status = Status::kInProgress;
  TraceContext trace_ctx;
  {
    absl::MutexLock lock(initiator_mu_);
    const auto it = initiator_posts_.find(handle);
    if (ABSL_PREDICT_FALSE(it == initiator_posts_.end() ||
                           !it->second->polled)) {
      return absl::NotFoundError("handle not found");
    }
    const std::shared_ptr<PostState>& post = it->second;
    {
      absl::MutexLock post_lock(post->mu);
      if (post->active_pins > 0) return Status::kInProgress;
      if (post->failed) {
        status = Status::kFailure;
      } else if (post->remaining_chunks == 0) {
        status = Status::kSuccess;
      } else {
        return Status::kInProgress;
      }
    }
    trace_ctx = post->trace_ctx;
    initiator_posts_.erase(it);
  }
  tracer_.RecordPollReaped(trace_ctx, handle);
  return status;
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

bool PostTracker::AddResponder(const PeerId& peer, const Handle handle,
                               const absl::Span<const RequestInfo> reqs,
                               const Metadata& metadata,
                               const uint64_t start_us) {
  // 1. Validate wire descriptors before taking locks or calling user callbacks.
  if (ABSL_PREDICT_FALSE(!peer.HasNonzeroIpPort() || handle == kInvalidHandle ||
                         reqs.empty())) {
    return false;
  }
  Op op = Op::kWrite;
  uint32_t total_chunks = 0;
  if (ABSL_PREDICT_FALSE(!ValidateResponderReqs(reqs, &op, &total_chunks))) {
    return false;
  }

  const ResponderKey key{peer, handle};
  std::shared_ptr<PostState> post;
  std::vector<Request> reply_reqs;
  std::vector<RequestInfo> reply_infos;
  bool notify_failure = false;

  // 2. Deduplicate, resolve buffers, and register under the responder lock.
  {
    absl::MutexLock lock(responder_mu_);
    if (responder_posts_.contains(key)) return true;
    if (failed_responders_.contains(key)) return false;

    auto record_failure = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(responder_mu_) {
      if (failed_responders_.size() >= kMaxFailedResponders) {
        failed_responders_.clear();
      }
      failed_responders_.insert(key);
      notify_failure = true;
    };

    if (ABSL_PREDICT_FALSE(resolve_cb_ == nullptr ||
                           (op == Op::kRead && on_recv_read_ == nullptr))) {
      record_failure();
    } else {
      post = std::make_shared<PostState>();
      post->handle = handle;
      post->peer = peer;
      post->op = op;
      post->start_mono_us = op == Op::kWrite ? start_us : 0;

      const RecvPostCallback* const recv_cb =
          recv_cb_ != nullptr ? &recv_cb_ : nullptr;
      if (ABSL_PREDICT_FALSE(!ResolveResponderPost(
              resolve_cb_, recv_cb, metadata, reqs, total_chunks, *post,
              reply_reqs, reply_infos))) {
        post.reset();
        record_failure();
      } else {
        responder_posts_.emplace(key, post);
      }
    }
  }

  // 3. Notify failure or dispatch the read reply outside all locks.
  if (notify_failure) {
    if (recv_cb_ != nullptr) {
      recv_cb_(Status::kFailure, metadata, CollectReqMetadata(reqs));
    }
    return false;
  }
  if (op == Op::kRead) {
    on_recv_read_(peer, std::move(post), std::move(reply_reqs),
                  std::move(reply_infos));
  }
  return true;
}

void PostTracker::Unpin(PostState& post) {
  OnDone cb;
  Status status = Status::kInProgress;
  int completion_worker_id = 0;
  {
    absl::MutexLock lock(post.mu);
    DCHECK_GT(post.active_pins, 0);
    --post.active_pins;
    cb = TakeReadyCallbackLocked(post, &status);
    completion_worker_id = post.completion_worker_id;
  }
  if (cb != nullptr) {
    std::move(cb)(status);
    if (post.is_initiator && post.op == Op::kWrite &&
        status == Status::kSuccess) {
      tracer_.RecordCallbackDone(post.trace_ctx, post.handle,
                                 completion_worker_id);
    }
  }
}

PostTracker::ChunkState PostTracker::AcquireRxChunk(
    const PeerId& peer, const DataHeader& chunk,
    std::shared_ptr<PostState>* const post_out, Byte** const dst_out) {
  if (post_out != nullptr) *post_out = nullptr;
  if (dst_out != nullptr) *dst_out = nullptr;
  if (ABSL_PREDICT_FALSE(chunk.len == 0)) return ChunkState::kInvalid;

  auto try_acquire = [&](std::shared_ptr<PostState> post) -> ChunkState {
    if (post == nullptr) return ChunkState::kInvalid;
    absl::MutexLock post_lock(post->mu);
    if (ABSL_PREDICT_FALSE(post->failed)) return ChunkState::kInvalid;
    const auto req_it = post->reqs.find(chunk.reqid);
    if (ABSL_PREDICT_FALSE(req_it == post->reqs.end())) {
      return ChunkState::kInvalid;
    }
    PostState::Req& req = req_it->second;
    if (ABSL_PREDICT_FALSE(!IsValidRxChunk(req, chunk))) {
      return ChunkState::kInvalid;
    }

    ChunkState& slot = req.chunks[chunk.index.value()];
    if (ABSL_PREDICT_FALSE(slot != ChunkState::kEmpty)) return slot;

    slot = ChunkState::kBusy;
    ++post->active_pins;
    if (dst_out != nullptr) *dst_out = req.buf + chunk.byte_offset;
    if (post_out != nullptr) *post_out = std::move(post);
    return ChunkState::kEmpty;
  };

  // Try responder write first; fall back to peer-bound initiator read if
  // absent or unmatched (e.g., colliding handle with distinct request IDs).
  const ChunkState state =
      try_acquire(findResponder(peer, chunk.handle, Op::kWrite));
  if (state != ChunkState::kInvalid) return state;
  return try_acquire(findInitiator(peer, chunk.handle, Op::kRead));
}

void PostTracker::ReleaseRxChunk(const DataHeader& chunk,
                                 const std::shared_ptr<PostState>& post,
                                 const bool success) {
  if (ABSL_PREDICT_FALSE(post == nullptr)) return;

  // 1. Update chunk/post progress and drop the RX pin unless completing.
  bool post_completed = false;
  OnDone cb;
  Status cb_status = Status::kInProgress;
  {
    absl::MutexLock post_lock(post->mu);
    const auto req_it = post->reqs.find(chunk.reqid);
    DCHECK(req_it != post->reqs.end());
    if (ABSL_PREDICT_FALSE(req_it == post->reqs.end())) return;
    PostState::Req& req = req_it->second;
    const uint32_t idx = chunk.index.value();
    DCHECK_LT(idx, req.chunks.size());
    DCHECK_EQ(req.chunks[idx], ChunkState::kBusy);
    DCHECK_GT(post->active_pins, 0);

    if (success) {
      req.chunks[idx] = ChunkState::kDone;
      DCHECK_GT(req.remaining, 0);
      --req.remaining;
      DCHECK_GT(post->remaining_chunks, 0);
      if (--post->remaining_chunks == 0 && !post->failed) post_completed = true;
    } else {
      req.chunks[idx] = ChunkState::kEmpty;
    }
    // Keep the RX pin held across latency recording and eviction so a
    // concurrent Unpin() or Poll() cannot observe completion before they
    // finish.
    if (!post_completed) {
      --post->active_pins;
      cb = TakeReadyCallbackLocked(*post, &cb_status);
    }
  }

  // 2. Record latency, evict, and drop the completion pin unlocked.
  if (post_completed) {
    if (post->start_mono_us != 0) {
      const uint64_t dur = util::MonoNowUs() - post->start_mono_us;
      auto& hist = post->is_initiator ? metrics_.read.e2e_latency_us
                                      : metrics_.recv_post_latency_us;
      hist.Record(dur);
    }
    evictIfMatch(post);
    Unpin(*post);
    return;
  }
  if (cb != nullptr) std::move(cb)(cb_status);
}

bool PostTracker::AckTxChunk(const PeerId& peer, const DataHeader& chunk,
                             const int worker_id) {
  bool req_done = false;
  bool post_completed = false;
  bool hold_pin = false;

  auto try_ack = [&](const std::shared_ptr<PostState>& post) -> bool {
    if (post == nullptr) return false;
    absl::MutexLock post_lock(post->mu);
    if (ABSL_PREDICT_FALSE(post->failed || post->remaining_chunks == 0)) {
      return false;
    }
    const auto req_it = post->reqs.find(chunk.reqid);
    if (ABSL_PREDICT_FALSE(req_it == post->reqs.end())) return false;
    PostState::Req& req = req_it->second;
    const uint32_t idx = chunk.index.value();
    if (ABSL_PREDICT_FALSE(idx >= req.chunks.size())) return false;
    if (req.chunks[idx] == ChunkState::kDone) return false;

    req.chunks[idx] = ChunkState::kDone;
    DCHECK_GT(req.remaining, 0);
    req_done = (--req.remaining == 0);
    DCHECK_GT(post->remaining_chunks, 0);
    if (--post->remaining_chunks == 0) {
      post_completed = true;
      post->completion_worker_id = worker_id;
    }
    // Hold a pin across post-lock tracing, latency recording, and eviction so
    // a concurrent Unpin() or Poll() cannot observe completion early.
    hold_pin = post_completed || (req_done && post->is_initiator);
    if (hold_pin) ++post->active_pins;
    return true;
  };

  // 1. Try peer-bound initiator write first; fall back to responder read if
  // absent, terminal (e.g. un-reaped polled write), or unmatched.
  std::shared_ptr<PostState> post =
      findInitiator(peer, chunk.handle, Op::kWrite);
  if (!try_ack(post)) {
    post = findResponder(peer, chunk.handle, Op::kRead);
    if (!try_ack(post)) return false;
  }

  // 2. Record traces/latency, evict if complete, and drop the pin unlocked.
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
  if (hold_pin) Unpin(*post);
  return post_completed;
}

bool PostTracker::Fail(const PeerId& peer, const Handle handle,
                       const bool is_initiator) {
  // 1. Locate (and evict if callback-driven) the target post in its role table.
  std::shared_ptr<PostState> post;
  if (is_initiator) {
    absl::MutexLock lock(initiator_mu_);
    const auto it = initiator_posts_.find(handle);
    if (it == initiator_posts_.end() || it->second->peer != peer) return false;
    post = it->second;
    if (!post->polled) initiator_posts_.erase(it);
  } else {
    absl::MutexLock lock(responder_mu_);
    const auto it = responder_posts_.find({peer, handle});
    if (it == responder_posts_.end()) return false;
    post = it->second;
    responder_posts_.erase(it);
  }

  // 2. Mark failed once, bump initiator error metrics, and run or defer cb.
  OnDone cb;
  {
    absl::MutexLock post_lock(post->mu);
    if (post->failed || post->remaining_chunks == 0) return false;
    post->failed = true;
    if (post->is_initiator) {
      auto& op_metrics =
          post->op == Op::kWrite ? metrics_.write : metrics_.read;
      op_metrics.errors.Add(1);
    }
    cb = TakeReadyCallbackLocked(*post, nullptr);
  }
  if (cb != nullptr) std::move(cb)(Status::kFailure);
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
    if (post->polled) return;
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
