#include "peregrine/src/internal/engine2/poll_table.h"

#include "absl/base/optimization.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/trace/trace_context.h"

namespace peregrine::internal::engine2 {

bool PollTable::Register(const Handle handle, const TraceContext& trace_ctx) {
  if (ABSL_PREDICT_FALSE(handle == kInvalidHandle)) return false;
  absl::MutexLock lock(mu_);
  return entries_
      .try_emplace(handle,
                   Entry{.status = Status::kInProgress, .trace_ctx = trace_ctx})
      .second;
}

void PollTable::Complete(const Handle handle, const Status status) {
  absl::MutexLock lock(mu_);
  if (const auto it = entries_.find(handle); it != entries_.end()) {
    it->second.status = status;
  }
}

void PollTable::Erase(const Handle handle) {
  absl::MutexLock lock(mu_);
  entries_.erase(handle);
}

absl::StatusOr<Status> PollTable::Poll(const Handle handle) {
  Status status = Status::kInProgress;
  TraceContext trace_ctx;
  {
    absl::MutexLock lock(mu_);
    const auto it = entries_.find(handle);
    if (ABSL_PREDICT_FALSE(it == entries_.end())) {
      return absl::NotFoundError("handle not found");
    }
    if (it->second.status == Status::kInProgress) {
      return Status::kInProgress;
    }
    status = it->second.status;
    trace_ctx = it->second.trace_ctx;
    entries_.erase(it);
  }
  tracer_.RecordPollReaped(trace_ctx, handle);
  return status;
}

}  // namespace peregrine::internal::engine2
