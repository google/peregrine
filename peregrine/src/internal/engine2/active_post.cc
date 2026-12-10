#include "peregrine/src/internal/engine2/active_post.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/log/check.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine2/post.h"

namespace peregrine::internal::engine2 {
namespace {

bool IsValidBufferRange(const Byte* const buf, const uint64_t len) {
  const uintptr_t base = reinterpret_cast<uintptr_t>(buf);
  return base != 0 && base <= std::numeric_limits<uintptr_t>::max() - len;
}

size_t NumBitsetWords(const uint32_t total_chunks,
                      const uint32_t bits_per_word) {
  return static_cast<size_t>((uint64_t{total_chunks} + bits_per_word - 1) /
                             bits_per_word);
}

}  // namespace

std::shared_ptr<ActivePost> ActivePost::CreateRx(
    Info info, const absl::Span<const RequestInfo> req_infos,
    const absl::Span<Byte* const> rx_bufs, OnDone on_done) {
  std::optional<std::vector<Req>> reqs = buildReqs(req_infos, rx_bufs);
  if (ABSL_PREDICT_FALSE(!reqs.has_value())) return nullptr;
  return std::shared_ptr<ActivePost>(
      new ActivePost(std::move(info), std::move(*reqs),
                     /*is_rx=*/true, std::move(on_done)));
}

std::shared_ptr<ActivePost> ActivePost::CreateTx(
    Info info, const absl::Span<const RequestInfo> req_infos,
    const absl::Span<Byte* const> tx_bufs, OnDone on_done) {
  std::optional<std::vector<Req>> reqs = buildReqs(req_infos, tx_bufs);
  if (ABSL_PREDICT_FALSE(!reqs.has_value())) return nullptr;
  return std::shared_ptr<ActivePost>(
      new ActivePost(std::move(info), std::move(*reqs),
                     /*is_rx=*/false, std::move(on_done)));
}

ActivePost::ActivePost(Info info, std::vector<Req> reqs, const bool is_rx,
                       OnDone on_done)
    : info_(std::move(info)),
      is_rx_(is_rx),
      reqs_(std::move(reqs)),
      remaining_chunks_(
          reqs_.empty() ? 0 : reqs_.back().chunk_base + reqs_.back().nchunks),
      on_done_(std::move(on_done)) {
  // Initialize RX chunk states for receiving posts, or a TX ACK bitset (plus
  // per-request remaining counts when tracing initiator writes) for sending
  // posts.
  if (is_rx_) {
    rx_chunks_.assign(remaining_chunks_, ChunkState::kEmpty);
  } else {
    tx_acked_bits_.assign(NumBitsetWords(remaining_chunks_, kBitsPerWord), 0);
    if (ABSL_PREDICT_FALSE(info_.is_initiator && info_.trace_ctx.is_traced)) {
      tx_req_remaining_.reserve(reqs_.size());
      for (const Req& req : reqs_) {
        tx_req_remaining_.push_back(req.nchunks);
      }
    }
  }
}

ActivePost::~ActivePost() {
  // Only deliver completion if the post reached a terminal state; non-terminal
  // teardown drops silently without firing user callbacks.
  if (terminal_status_ != Status::kInProgress && on_done_ != nullptr) {
    std::move(on_done_)(terminal_status_);
  }
}

void ActivePost::SetPostInfo(std::vector<Byte> post_info) {
  DCHECK(post_info_.empty());
  post_info_ = std::move(post_info);
}

void ActivePost::SetOnDone(OnDone cb) {
  absl::MutexLock lock(mu_);
  on_done_ = std::move(cb);
}

ActivePost::AcquireResult ActivePost::AcquireRx(const DataHeader& chunk) {
  if (ABSL_PREDICT_FALSE(!is_rx_)) return {};
  const Req* const req = findReq(chunk.reqid);
  if (ABSL_PREDICT_FALSE(req == nullptr || !isValidRxChunk(*req, chunk))) {
    return {};
  }
  const uint32_t flat_idx = req->chunk_base + chunk.index.value();

  absl::MutexLock lock(mu_);
  if (ABSL_PREDICT_FALSE(terminal_status_ != Status::kInProgress ||
                         flat_idx >= rx_chunks_.size())) {
    return {};
  }
  ChunkState& slot = rx_chunks_[flat_idx];
  if (ABSL_PREDICT_FALSE(slot != ChunkState::kEmpty)) return {.state = slot};

  slot = ChunkState::kBusy;
  return {.state = ChunkState::kEmpty, .dst = req->buf + chunk.byte_offset};
}

bool ActivePost::CompleteRx(const DataHeader& chunk) {
  if (ABSL_PREDICT_FALSE(!is_rx_)) return false;
  const std::optional<uint32_t> flat_idx = chunkIndex(chunk);
  if (ABSL_PREDICT_FALSE(!flat_idx.has_value())) return false;

  absl::MutexLock lock(mu_);
  if (ABSL_PREDICT_FALSE(*flat_idx >= rx_chunks_.size() ||
                         rx_chunks_[*flat_idx] != ChunkState::kBusy)) {
    return false;
  }
  rx_chunks_[*flat_idx] = ChunkState::kDone;
  DCHECK_GT(remaining_chunks_, 0);
  if (--remaining_chunks_ == 0 && terminal_status_ == Status::kInProgress) {
    terminal_status_ = Status::kSuccess;
    return true;
  }
  return false;
}

void ActivePost::AbortRx(const DataHeader& chunk) {
  if (ABSL_PREDICT_FALSE(!is_rx_)) return;
  const std::optional<uint32_t> flat_idx = chunkIndex(chunk);
  if (ABSL_PREDICT_FALSE(!flat_idx.has_value())) return;

  absl::MutexLock lock(mu_);
  if (ABSL_PREDICT_FALSE(*flat_idx >= rx_chunks_.size() ||
                         rx_chunks_[*flat_idx] != ChunkState::kBusy)) {
    return;
  }
  rx_chunks_[*flat_idx] = ChunkState::kEmpty;
}

ActivePost::AckResult ActivePost::AckTx(const DataHeader& chunk) {
  if (ABSL_PREDICT_FALSE(is_rx_)) return {};
  const std::optional<uint32_t> flat_idx = chunkIndex(chunk);
  if (ABSL_PREDICT_FALSE(!flat_idx.has_value())) return {};

  const size_t word = *flat_idx / kBitsPerWord;
  const uint64_t mask = uint64_t{1} << (*flat_idx % kBitsPerWord);

  absl::MutexLock lock(mu_);
  if (ABSL_PREDICT_FALSE(terminal_status_ != Status::kInProgress ||
                         word >= tx_acked_bits_.size())) {
    return {};
  }
  if ((tx_acked_bits_[word] & mask) != 0) return {};  // Duplicate ACK.

  tx_acked_bits_[word] |= mask;
  AckResult result;
  // Non-empty only for traced initiator writes.
  if (!tx_req_remaining_.empty()) {
    const uint32_t req_idx = chunk.reqid.value() - 1;
    DCHECK_GT(tx_req_remaining_[req_idx], 0);
    result.req_done = (--tx_req_remaining_[req_idx] == 0);
  }
  DCHECK_GT(remaining_chunks_, 0);
  if (--remaining_chunks_ == 0) {
    terminal_status_ = Status::kSuccess;
    result.post_done = true;
  }
  return result;
}

bool ActivePost::TryFail() {
  absl::MutexLock lock(mu_);
  if (terminal_status_ != Status::kInProgress) return false;
  terminal_status_ = Status::kFailure;
  return true;
}

bool ActivePost::IsInProgress() const {
  absl::MutexLock lock(mu_);
  return terminal_status_ == Status::kInProgress;
}

std::optional<std::vector<ActivePost::Req>> ActivePost::buildReqs(
    const absl::Span<const RequestInfo> req_infos,
    const absl::Span<Byte* const> bufs) {
  if (ABSL_PREDICT_FALSE(req_infos.empty() ||
                         req_infos.size() != bufs.size())) {
    return std::nullopt;
  }
  std::vector<Req> reqs;
  reqs.reserve(req_infos.size());
  uint64_t chunk_base = 0;
  for (size_t i = 0; i < req_infos.size(); ++i) {
    const RequestInfo& info = req_infos[i];
    Byte* const buf = bufs[i];
    if (ABSL_PREDICT_FALSE(info.reqid.value() != i + 1 || info.total_len == 0 ||
                           info.nchunks != ChunkCount(info.total_len) ||
                           !IsValidBufferRange(buf, info.total_len) ||
                           chunk_base + info.nchunks >
                               std::numeric_limits<uint32_t>::max())) {
      return std::nullopt;
    }
    reqs.push_back(Req{
        .buf = buf,
        .total_len = info.total_len,
        .chunk_base = static_cast<uint32_t>(chunk_base),
        .nchunks = info.nchunks,
    });
    chunk_base += info.nchunks;
  }
  return reqs;
}

// Checks exact contiguous chunk geometry against a request whose buffer range
// was already overflow-validated at registration time.
bool ActivePost::isValidRxChunk(const Req& req, const DataHeader& chunk) {
  const uint32_t idx = chunk.index.value();
  if (ABSL_PREDICT_FALSE(idx >= req.nchunks || req.buf == nullptr)) {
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

const ActivePost::Req* ActivePost::findReq(const ReqId reqid) const {
  const uint32_t id = reqid.value();
  if (ABSL_PREDICT_FALSE(id == 0 || id > reqs_.size())) return nullptr;
  return &reqs_[id - 1];
}

std::optional<uint32_t> ActivePost::chunkIndex(const DataHeader& chunk) const {
  const Req* const req = findReq(chunk.reqid);
  const uint32_t idx = chunk.index.value();
  if (ABSL_PREDICT_FALSE(req == nullptr || idx >= req->nchunks)) {
    return std::nullopt;
  }
  return req->chunk_base + idx;
}

}  // namespace peregrine::internal::engine2
