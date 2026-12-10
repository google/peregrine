#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_WORK_QUEUE_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_WORK_QUEUE_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal::engine2 {

// One chunk of one request (or a control-only post-info frame), claimed by a
// worker to send.
struct ChunkClaim {
  std::shared_ptr<const ActivePost> post;
  size_t request_index = 0;
  uint32_t chunk_index = 0;
};

// Per-peer queue of outgoing posts sliced into chunks for workers to pull.
//
// Thread-safety: This class is thread-safe.
class PeerWorkQueue final {
 public:
  PeerWorkQueue() = default;

  DISALLOW_COPY(PeerWorkQueue);
  DISALLOW_MOVE(PeerWorkQueue);

  ~PeerWorkQueue() = default;

  // Appends a post to the queue.
  void Enqueue(std::shared_ptr<ActivePost> post) ABSL_LOCKS_EXCLUDED(mu_);

  // Claims the next chunk of the oldest queued post, or returns nullopt if the
  // queue is empty.
  std::optional<ChunkClaim> TryPull() ABSL_LOCKS_EXCLUDED(mu_);

  // Drops queued posts matching the handle (and role when specified).
  // Already-claimed chunks are not affected.
  void Purge(Handle handle, std::optional<bool> is_initiator = std::nullopt)
      ABSL_LOCKS_EXCLUDED(mu_);

  // Removes all queued posts and returns them so callers can drop them outside
  // locks.
  std::vector<std::shared_ptr<ActivePost>> Drain() ABSL_LOCKS_EXCLUDED(mu_);

 private:
  // Queued post paired with the cursor of the next unclaimed chunk.
  struct Entry {
    std::shared_ptr<ActivePost> post;
    size_t next_request = 0;
    uint32_t next_chunk = 0;
  };

  absl::Mutex mu_;
  std::deque<Entry> queue_ ABSL_GUARDED_BY(mu_);
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_WORK_QUEUE_H_
