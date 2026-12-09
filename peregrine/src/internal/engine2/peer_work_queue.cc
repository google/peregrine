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
#include "peregrine/src/api/transport_types.h"

namespace peregrine::internal::engine2 {

void PeerWorkQueue::Enqueue(std::shared_ptr<QueuedPost> post) {
  DCHECK(post != nullptr);
  DCHECK(!post->req_infos.empty());
  DCHECK_EQ(post->post.requests.size(), post->req_infos.size());

  absl::MutexLock lock(mu_);
  queue_.push_back(Entry{.post = std::move(post)});
}

std::optional<ChunkClaim> PeerWorkQueue::TryPull() {
  absl::MutexLock lock(mu_);
  if (queue_.empty()) return std::nullopt;
  Entry& front = queue_.front();
  if (ABSL_PREDICT_FALSE(front.post->control_only)) {
    ChunkClaim claim = {.post = std::move(front.post)};
    queue_.pop_front();
    return claim;
  }
  const uint32_t nchunks = front.post->req_infos[front.next_request].nchunks;
  ChunkClaim claim = {
      .post = front.post,
      .request_index = front.next_request,
      .chunk_index = front.next_chunk++,
  };
  if (front.next_chunk >= nchunks) {
    ++front.next_request;
    front.next_chunk = 0;
    if (front.next_request >= front.post->req_infos.size()) {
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
      if (entry.post->post.handle != handle) return false;
      if (is_initiator.has_value()) {
        const auto& state = entry.post->state;
        if (state != nullptr && state->is_initiator() != *is_initiator) {
          return false;
        }
      }
      removed.push_back(std::move(entry.post));
      return true;
    });
  }
}

std::vector<std::shared_ptr<QueuedPost>> PeerWorkQueue::Drain() {
  absl::MutexLock lock(mu_);
  std::vector<std::shared_ptr<QueuedPost>> posts;
  posts.reserve(queue_.size());
  for (Entry& entry : queue_) {
    posts.push_back(std::move(entry.post));
  }
  queue_.clear();
  return posts;
}

}  // namespace peregrine::internal::engine2
