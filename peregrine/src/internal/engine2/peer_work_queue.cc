#include "peregrine/src/internal/engine2/peer_work_queue.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/log/check.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/engine2/active_post.h"

namespace peregrine::internal::engine2 {

void PeerWorkQueue::Enqueue(std::shared_ptr<ActivePost> post) {
  DCHECK(post != nullptr);
  DCHECK(!post->is_rx() || !post->post_info().empty());

  absl::MutexLock lock(mu_);
  queue_.push_back(Entry{.post = std::move(post)});
}

std::optional<ChunkClaim> PeerWorkQueue::TryPull() {
  absl::MutexLock lock(mu_);
  if (queue_.empty()) return std::nullopt;
  Entry& front = queue_.front();
  if (ABSL_PREDICT_FALSE(front.post->is_rx())) {
    ChunkClaim claim = {.post = std::move(front.post)};
    queue_.pop_front();
    return claim;
  }
  const absl::Span<const ActivePost::Req> reqs = front.post->reqs();
  const size_t req_idx = front.next_request;
  const uint32_t chunk_idx = front.next_chunk++;
  const bool done_req = front.next_chunk >= reqs[req_idx].nchunks;
  const bool last_chunk = done_req && (req_idx + 1 >= reqs.size());
  ChunkClaim claim = {
      .post = last_chunk ? std::move(front.post) : front.post,
      .request_index = req_idx,
      .chunk_index = chunk_idx,
  };
  if (last_chunk) {
    queue_.pop_front();
  } else if (done_req) {
    ++front.next_request;
    front.next_chunk = 0;
  }
  return claim;
}

void PeerWorkQueue::Purge(const Handle handle,
                          const std::optional<bool> is_initiator) {
  // Drop removed posts after releasing `mu_` so deferred completion callbacks
  // never run under the queue lock.
  std::vector<std::shared_ptr<ActivePost>> removed;
  {
    absl::MutexLock lock(mu_);
    std::erase_if(queue_, [handle, is_initiator, &removed](Entry& entry) {
      const ActivePost& post = *entry.post;
      if (post.handle() != handle) return false;
      if (is_initiator.has_value() && post.is_initiator() != *is_initiator) {
        return false;
      }
      removed.push_back(std::move(entry.post));
      return true;
    });
  }
}

std::vector<std::shared_ptr<ActivePost>> PeerWorkQueue::Drain() {
  absl::MutexLock lock(mu_);
  std::vector<std::shared_ptr<ActivePost>> posts;
  posts.reserve(queue_.size());
  for (Entry& entry : queue_) {
    posts.push_back(std::move(entry.post));
  }
  queue_.clear();
  return posts;
}

}  // namespace peregrine::internal::engine2
