#include "peregrine/src/internal/engine2/peer_work_queue.h"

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

void PeerWorkQueue::Enqueue(std::shared_ptr<QueuedPost> post) {
  DCHECK(post != nullptr);
  DCHECK(post->state != nullptr);
  DCHECK(!post->state->is_rx() || !post->post_info.empty());

  absl::MutexLock lock(mu_);
  queue_.push_back(Entry{.post = std::move(post)});
}

std::optional<ChunkClaim> PeerWorkQueue::TryPull() {
  absl::MutexLock lock(mu_);
  if (queue_.empty()) return std::nullopt;
  Entry& front = queue_.front();
  if (ABSL_PREDICT_FALSE(front.post->state->is_rx())) {
    ChunkClaim claim = {.post = std::move(front.post)};
    queue_.pop_front();
    return claim;
  }
  const absl::Span<const ActivePost::Req> reqs = front.post->state->reqs();
  const uint32_t nchunks = reqs[front.next_request].nchunks;
  ChunkClaim claim = {
      .post = front.post,
      .request_index = front.next_request,
      .chunk_index = front.next_chunk++,
  };
  if (front.next_chunk >= nchunks) {
    ++front.next_request;
    front.next_chunk = 0;
    if (front.next_request >= reqs.size()) {
      queue_.pop_front();
    }
  }
  return claim;
}

void PeerWorkQueue::Purge(const Handle handle,
                          const std::optional<bool> is_initiator) {
  // Drop removed posts after releasing `mu_` so deferred completion callbacks
  // never run under the queue lock.
  std::vector<std::shared_ptr<QueuedPost>> removed;
  {
    absl::MutexLock lock(mu_);
    std::erase_if(queue_, [handle, is_initiator, &removed](Entry& entry) {
      const ActivePost& state = *entry.post->state;
      if (state.handle() != handle) return false;
      if (is_initiator.has_value() && state.is_initiator() != *is_initiator) {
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
  for (const Entry& entry : queue_) {
    // Pin each ActivePost before clearing `queue_` so dropping `QueuedPost`
    // under the lock never runs `~ActivePost()` completion callbacks.
    posts.push_back(entry.post->state);
  }
  queue_.clear();
  return posts;
}

}  // namespace peregrine::internal::engine2
