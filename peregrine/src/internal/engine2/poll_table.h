#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_POLL_TABLE_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_POLL_TABLE_H_

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal::engine2 {

// Tracks completion statuses for polled handles.
//
// Thread-safety: This class is thread-safe.
class PollTable final {
 public:
  explicit PollTable(TraceRecorder& tracer) : tracer_(tracer) {}

  DISALLOW_COPY(PollTable);
  DISALLOW_MOVE(PollTable);

  ~PollTable() = default;

  // Registers `handle` as in-progress. Returns false if `handle` is invalid or
  // already tracked.
  bool Register(Handle handle, const TraceContext& trace_ctx)
      ABSL_LOCKS_EXCLUDED(mu_);

  // Updates `handle` with its terminal status. No-op if `handle` is not
  // tracked.
  void Complete(Handle handle, Status status) ABSL_LOCKS_EXCLUDED(mu_);

  // Removes `handle` from the table if present.
  void Erase(Handle handle) ABSL_LOCKS_EXCLUDED(mu_);

  // Returns the status of `handle` and removes it once terminal. Returns
  // `NotFound` if `handle` is not tracked.
  absl::StatusOr<Status> Poll(Handle handle) ABSL_LOCKS_EXCLUDED(mu_);

 private:
  struct Entry {
    Status status = Status::kInProgress;
    TraceContext trace_ctx;
  };

 private:
  TraceRecorder& tracer_;

  mutable absl::Mutex mu_;
  absl::flat_hash_map<Handle, Entry> entries_ ABSL_GUARDED_BY(mu_);
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_POLL_TABLE_H_
