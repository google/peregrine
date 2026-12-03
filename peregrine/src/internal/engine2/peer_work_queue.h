#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_WORK_QUEUE_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_WORK_QUEUE_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/inlined_vector.h"
#include "absl/log/check.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/chunk/header_flatbuf.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/post_tracker.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal::engine2 {

// A post queued for transfer along with its request descriptors.
struct QueuedPost {
  Post post;
  std::vector<RequestInfo> req_infos;
  // Pre-serialized post-info frame shared read-only across channels; inline
  // capacity covers up to 4-request posts without extra heap allocation.
  static constexpr size_t kInlinePostInfoBytes =
      HeaderUtil::kSize + 4 * HeaderUtil::kRequestInfoSize;
  absl::InlinedVector<Byte, kInlinePostInfoBytes> post_info;
  // When true, send only the pre-serialized post-info frame once (no data
  // chunks), used for initiator read requests.
  bool control_only = false;

  QueuedPost() = default;
  DISALLOW_COPY(QueuedPost);
  DISALLOW_MOVE(QueuedPost);
  ~QueuedPost() {
    if (state_ != nullptr) {
      DCHECK(tracker_ != nullptr);
      tracker_->Unpin(*state_);
    }
  }

  // Adopts the pre-acquired TX pin on `state` from `tracker` for the lifetime
  // of this queued post. `tracker` must outlive this `QueuedPost`.
  void AdoptState(PostTracker& tracker,
                  std::shared_ptr<PostTracker::PostState> state) {
    DCHECK(state_ == nullptr);
    DCHECK(state != nullptr);
    if (state == nullptr) return;
    tracker_ = &tracker;
    state_ = std::move(state);
  }

  const std::shared_ptr<PostTracker::PostState>& state() const {
    return state_;
  }

 private:
  PostTracker* tracker_ = nullptr;
  std::shared_ptr<PostTracker::PostState> state_;
};

// One chunk of one request (or a control-only post-info frame), claimed by a
// worker to send.
struct ChunkClaim {
  std::shared_ptr<const QueuedPost> post;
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

  // Appends `post` to the queue.
  void Enqueue(std::shared_ptr<QueuedPost> post) ABSL_LOCKS_EXCLUDED(mu_);

  // Claims the next chunk of the oldest queued post, or returns nullopt if the
  // queue is empty.
  std::optional<ChunkClaim> TryPull() ABSL_LOCKS_EXCLUDED(mu_);

  // Drops queued posts matching `handle` (and `is_initiator` when specified).
  // Already-claimed chunks are not affected.
  void Purge(Handle handle, std::optional<bool> is_initiator = std::nullopt)
      ABSL_LOCKS_EXCLUDED(mu_);

  // Removes and returns all queued posts so callers can fail and release them
  // outside queue locks.
  std::vector<std::shared_ptr<QueuedPost>> Drain() ABSL_LOCKS_EXCLUDED(mu_);

 private:
  // Queued post paired with the cursor of the next unclaimed chunk.
  struct Entry {
    std::shared_ptr<QueuedPost> post;
    size_t next_request = 0;
    uint32_t next_chunk = 0;
  };

 private:
  absl::Mutex mu_;
  std::deque<Entry> queue_ ABSL_GUARDED_BY(mu_);
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_PEER_WORK_QUEUE_H_
