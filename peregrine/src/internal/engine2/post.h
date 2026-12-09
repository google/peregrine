#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_POST_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_POST_H_

#include <cstddef>
#include <cstdint>

namespace peregrine::internal::engine2 {

// Fixed chunk size used to slice requests into work items.
inline constexpr size_t kChunkSize = 2 * 1024 * 1024;

// Returns the number of fixed-size chunks needed for a non-empty transfer.
constexpr uint64_t ChunkCount(uint64_t total_len) {
  return (total_len - 1) / kChunkSize + 1;
}

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_POST_H_
