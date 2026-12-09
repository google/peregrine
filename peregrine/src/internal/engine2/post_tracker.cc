#include "peregrine/src/internal/engine2/post_tracker.h"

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
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/clock.h"

namespace peregrine::internal::engine2 {
namespace {

constexpr size_t kMaxFailedResponders = 256;

bool IsValidBufferRange(const Byte* const buf, const uint64_t len) {
  const uintptr_t base = reinterpret_cast<uintptr_t>(buf);
  return base != 0 && base <= std::numeric_limits<uintptr_t>::max() - len;
}

bool IsValidReqInfo(const RequestInfo& info, const size_t index, const Op op) {
  return info.IsValid() && info.op == op && info.reqid.value() == index + 1 &&
         info.nchunks == ChunkCount(info.total_len);
}

// Validates initiator requests and descriptors, checking for chunk-count
// overflow and returning each request's local buffer pointer.
absl::StatusOr<std::vector<Byte*>> ValidateInitiatorReqs(
    const Op op, const absl::Span<const Request> reqs,
    const absl::Span<const RequestInfo> req_infos) {
  std::vector<Byte*> bufs;
  bufs.reserve(reqs.size());
  uint64_t total_chunks = 0;
  for (size_t i = 0; i < req_infos.size(); ++i) {
    const Request& req = reqs[i];
    const RequestInfo& info = req_infos[i];
    if (ABSL_PREDICT_FALSE(!req.IsValid() || req.op != op ||
                           info.total_len != req.len ||
                           !IsValidReqInfo(info, i, op))) {
      return absl::InvalidArgumentError("invalid request descriptor");
    }
    if (ABSL_PREDICT_FALSE(!IsValidBufferRange(req.laddr, info.total_len))) {
      return absl::InvalidArgumentError("invalid request buffer range");
    }
    total_chunks += info.nchunks;
    if (ABSL_PREDICT_FALSE(total_chunks >
                           std::numeric_limits<uint32_t>::max())) {
      return absl::InvalidArgumentError("chunk count overflow");
    }
    bufs.push_back(req.laddr);
  }
  return bufs;
}

// Validates incoming wire descriptors (uniform op, dense 1-based request IDs,
// chunk geometry, and no chunk overflow) before taking locks or callbacks.
std::optional<Op> ValidateResponderReqs(
    const absl::Span<const RequestInfo> reqs) {
  const Op op = reqs[0].op;
  if (ABSL_PREDICT_FALSE(op != Op::kWrite && op != Op::kRead)) {
    return std::nullopt;
  }

  uint64_t total_chunks = 0;
  for (size_t i = 0; i < reqs.size(); ++i) {
    if (ABSL_PREDICT_FALSE(!IsValidReqInfo(reqs[i], i, op))) {
      return std::nullopt;
    }
    total_chunks += reqs[i].nchunks;
    if (ABSL_PREDICT_FALSE(total_chunks >
                           std::numeric_limits<uint32_t>::max())) {
      return std::nullopt;
    }
  }
  return op;
}

std::vector<Metadata> CollectReqMetadata(
    const absl::Span<const RequestInfo> reqs) {
  std::vector<Metadata> metas;
  metas.reserve(reqs.size());
  for (const RequestInfo& req : reqs) metas.push_back(req.metadata);
  return metas;
}

}  // namespace

PostTracker::PostTracker(EngineMetrics& metrics, TraceRecorder& tracer,
                         RecvPostCallback recv_cb,
                         ResolveAddrCallback resolve_cb)
    : metrics_(metrics),
      tracer_(tracer),
      recv_cb_(std::move(recv_cb)),
      resolve_cb_(std::move(resolve_cb)) {}

absl::StatusOr<std::shared_ptr<ActivePost>> PostTracker::AddInitiator(
    const Handle handle, const PeerId& peer,
    const absl::Span<const Request> reqs,
    const absl::Span<const RequestInfo> req_infos,
    ActivePost::OnDone on_complete, const uint64_t start_mono_us,
    const TraceContext& trace_ctx) {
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

  absl::StatusOr<std::vector<Byte*>> bufs =
      ValidateInitiatorReqs(op, reqs, req_infos);
  if (ABSL_PREDICT_FALSE(!bufs.ok())) return bufs.status();

  const ActivePost::Info info{
      .handle = handle,
      .peer = peer,
      .op = op,
      .is_initiator = true,
      .start_mono_us = start_mono_us,
      .trace_ctx = trace_ctx,
  };
  std::shared_ptr<ActivePost> post =
      op == Op::kRead
          ? ActivePost::CreateRx(info, req_infos, *bufs, std::move(on_complete))
          : ActivePost::CreateTx(info, req_infos, *bufs,
                                 std::move(on_complete));
  if (ABSL_PREDICT_FALSE(post == nullptr)) {
    return absl::InvalidArgumentError("invalid post descriptors");
  }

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

absl::StatusOr<std::shared_ptr<ActivePost>> PostTracker::AddResponder(
    const PeerId& peer, const Handle handle,
    const absl::Span<const RequestInfo> reqs, const Metadata& metadata,
    const uint64_t start_us) {
  if (ABSL_PREDICT_FALSE(!peer.HasNonzeroIpPort() || handle == kInvalidHandle ||
                         reqs.empty())) {
    return absl::InvalidArgumentError("invalid responder post header");
  }
  const std::optional<Op> op = ValidateResponderReqs(reqs);
  if (ABSL_PREDICT_FALSE(!op.has_value())) {
    return absl::InvalidArgumentError("invalid responder request descriptors");
  }

  const ResponderKey key{peer, handle};
  std::shared_ptr<ActivePost> post;
  bool notify_failure = false;
  {
    absl::MutexLock lock(responder_mu_);
    if (responder_posts_.contains(key)) {
      return absl::AlreadyExistsError("responder handle already active");
    }
    if (failed_responders_.contains(key)) {
      return absl::FailedPreconditionError(
          "responder registration previously failed");
    }

    if (std::optional<std::vector<Byte*>> bufs =
            resolveResponderBuffers(metadata, reqs);
        ABSL_PREDICT_TRUE(bufs.has_value())) {
      const ActivePost::Info info{
          .handle = handle,
          .peer = peer,
          .op = *op,
          .is_initiator = false,
          .start_mono_us = *op == Op::kWrite ? start_us : 0,
      };
      ActivePost::OnDone on_done;
      if (recv_cb_ != nullptr) {
        on_done = [this, metadata, req_metas = CollectReqMetadata(reqs)](
                      Status s) { recv_cb_(s, metadata, req_metas); };
      }
      post = *op == Op::kWrite
                 ? ActivePost::CreateRx(info, reqs, *bufs, std::move(on_done))
                 : ActivePost::CreateTx(info, reqs, *bufs, std::move(on_done));
      if (ABSL_PREDICT_FALSE(post == nullptr)) {
        return absl::InvalidArgumentError("invalid responder post descriptors");
      }
      responder_posts_.emplace(key, post);
    } else {
      if (failed_responders_.size() >= kMaxFailedResponders) {
        failed_responders_.clear();
      }
      failed_responders_.insert(key);
      notify_failure = true;
    }
  }

  if (notify_failure) {
    if (recv_cb_ != nullptr) {
      recv_cb_(Status::kFailure, metadata, CollectReqMetadata(reqs));
    }
    return absl::FailedPreconditionError("failed to resolve responder buffers");
  }
  return post;
}

PostTracker::AcquireRxResult PostTracker::AcquireRxChunk(
    const PeerId& peer, const DataHeader& chunk) {
  if (ABSL_PREDICT_FALSE(chunk.len == 0)) return {};

  std::shared_ptr<ActivePost> post =
      chunk.IsReadData() ? findInitiator(peer, chunk.handle, Op::kRead)
                         : findResponder(peer, chunk.handle, Op::kWrite);
  if (post == nullptr) return {};

  const ActivePost::AcquireResult res = post->AcquireRx(chunk);
  if (ABSL_PREDICT_TRUE(res.state == ChunkState::kEmpty)) {
    return {
        .state = ChunkState::kEmpty, .post = std::move(post), .dst = res.dst};
  }
  return {.state = res.state};
}

void PostTracker::CompleteRxChunk(const DataHeader& chunk,
                                  std::shared_ptr<ActivePost> post) {
  if (ABSL_PREDICT_FALSE(post == nullptr)) return;

  // Record latency and evict while local `post` keeps ~ActivePost() deferred.
  if (post->CompleteRx(chunk)) {
    if (post->start_mono_us() != 0) {
      const uint64_t dur = util::MonoNowUs() - post->start_mono_us();
      auto& hist = post->is_initiator() ? metrics_.read.e2e_latency_us
                                        : metrics_.recv_post_latency_us;
      hist.Record(dur);
    }
    evictIfMatch(post);
  }
}

void PostTracker::AbortRxChunk(const DataHeader& chunk,
                               std::shared_ptr<ActivePost> post) {
  if (ABSL_PREDICT_FALSE(post == nullptr)) return;
  post->AbortRx(chunk);
}

bool PostTracker::AckTxChunk(const PeerId& peer, const DataHeader& chunk,
                             const int worker_id) {
  std::shared_ptr<ActivePost> post =
      chunk.IsReadData() ? findResponder(peer, chunk.handle, Op::kRead)
                         : findInitiator(peer, chunk.handle, Op::kWrite);
  if (post == nullptr) return false;

  const ActivePost::AckResult ack = post->AckTx(chunk);
  // Record traces/latency and evict while local `post` keeps ~ActivePost()
  // deferred until after these finish.
  if (ack.req_done && post->is_initiator()) {
    tracer_.RecordRequestDone(post->trace_ctx(), post->handle(), chunk.reqid,
                              chunk.index, worker_id);
  }
  if (ack.post_done) {
    if (post->is_initiator()) {
      tracer_.RecordAllRequestsDone(post->trace_ctx(), post->handle(),
                                    chunk.reqid, chunk.index, worker_id);
      if (post->start_mono_us() != 0) {
        metrics_.write.e2e_latency_us.Record(util::MonoNowUs() -
                                             post->start_mono_us());
      }
    }
    evictIfMatch(post);
  }
  return ack.post_done;
}

bool PostTracker::Fail(const PeerId& peer, const Handle handle,
                       const bool is_initiator) {
  // Declared before locks so ~ActivePost() always runs after mutexes release.
  std::shared_ptr<ActivePost> post;
  if (is_initiator) {
    absl::MutexLock lock(initiator_mu_);
    const auto it = initiator_posts_.find(handle);
    if (it == initiator_posts_.end() || it->second->peer() != peer) {
      return false;
    }
    post = std::move(it->second);
    initiator_posts_.erase(it);
  } else {
    absl::MutexLock lock(responder_mu_);
    const auto it = responder_posts_.find({peer, handle});
    if (it == responder_posts_.end()) return false;
    post = std::move(it->second);
    responder_posts_.erase(it);
  }

  if (!post->TryFail()) return false;
  if (post->is_initiator()) {
    auto& op_metrics =
        post->op() == Op::kWrite ? metrics_.write : metrics_.read;
    op_metrics.errors.Add(1);
  }
  return true;
}

std::vector<std::shared_ptr<ActivePost>> PostTracker::FailPeer(
    const PeerId& peer) {
  std::vector<std::shared_ptr<ActivePost>> evicted;
  {
    absl::MutexLock lock(initiator_mu_);
    absl::erase_if(initiator_posts_, [&](auto& kv) {
      if (kv.second->peer() != peer) return false;
      evicted.push_back(std::move(kv.second));
      return true;
    });
  }
  {
    absl::MutexLock lock(responder_mu_);
    absl::erase_if(responder_posts_, [&](auto& kv) {
      if (kv.first.first != peer) return false;
      evicted.push_back(std::move(kv.second));
      return true;
    });
    absl::erase_if(failed_responders_,
                   [&](const ResponderKey& key) { return key.first == peer; });
  }
  for (const std::shared_ptr<ActivePost>& post : evicted) {
    if (post->TryFail() && post->is_initiator()) {
      auto& op_metrics =
          post->op() == Op::kWrite ? metrics_.write : metrics_.read;
      op_metrics.errors.Add(1);
    }
  }
  return evicted;
}

std::optional<std::vector<Byte*>> PostTracker::resolveResponderBuffers(
    const Metadata& metadata, const absl::Span<const RequestInfo> reqs) const {
  if (ABSL_PREDICT_FALSE(resolve_cb_ == nullptr)) return std::nullopt;
  std::vector<Byte*> bufs;
  bufs.reserve(reqs.size());
  for (const RequestInfo& req : reqs) {
    const absl::Span<Byte> buf = resolve_cb_(metadata, req.metadata);
    const uint64_t extent = req.recipe.BufferExtent(req.total_len);
    if (ABSL_PREDICT_FALSE(extent == 0 || extent > buf.size() ||
                           !IsValidBufferRange(buf.data(), buf.size()))) {
      return std::nullopt;
    }
    bufs.push_back(buf.data());
  }
  return bufs;
}

std::shared_ptr<ActivePost> PostTracker::findInitiator(const PeerId& peer,
                                                       const Handle handle,
                                                       const Op op) {
  absl::ReaderMutexLock lock(initiator_mu_);
  const auto it = initiator_posts_.find(handle);
  if (it != initiator_posts_.end() && it->second->peer() == peer &&
      it->second->op() == op) {
    return it->second;
  }
  return nullptr;
}

std::shared_ptr<ActivePost> PostTracker::findResponder(const PeerId& peer,
                                                       const Handle handle,
                                                       const Op op) {
  absl::ReaderMutexLock lock(responder_mu_);
  const auto it = responder_posts_.find({peer, handle});
  if (it != responder_posts_.end() && it->second->op() == op) {
    return it->second;
  }
  return nullptr;
}

void PostTracker::evictIfMatch(const std::shared_ptr<ActivePost>& post) {
  if (post->is_initiator()) {
    absl::MutexLock lock(initiator_mu_);
    if (const auto it = initiator_posts_.find(post->handle());
        it != initiator_posts_.end() && it->second == post) {
      initiator_posts_.erase(it);
    }
  } else {
    absl::MutexLock lock(responder_mu_);
    if (const auto it = responder_posts_.find({post->peer(), post->handle()});
        it != responder_posts_.end() && it->second == post) {
      responder_posts_.erase(it);
    }
  }
}

}  // namespace peregrine::internal::engine2
