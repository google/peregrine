#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_POST_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_POST_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/trace/trace_context.h"

namespace peregrine::internal::engine2 {

// Fixed chunk size used to slice requests into work items.
inline constexpr size_t kChunkSize = 2 * 1024 * 1024;

// Returns the number of fixed-size chunks needed for a non-empty transfer.
inline constexpr uint64_t ChunkCount(uint64_t total_len) {
  return (total_len - 1) / kChunkSize + 1;
}

// A batch of requests to one peer, identified by `handle`.
struct Post {
  Handle handle;
  std::vector<Request> requests;
  Metadata metadata = {};
  TraceContext trace_ctx;
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_POST_H_
