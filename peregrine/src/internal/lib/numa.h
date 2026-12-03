#ifndef PEREGRINE_SRC_INTERNAL_LIB_NUMA_H_
#define PEREGRINE_SRC_INTERNAL_LIB_NUMA_H_

#include <vector>

#include "absl/status/status.h"
#include "absl/types/span.h"

namespace peregrine::internal {

// Sentinel indicating no NUMA node is known or associated (e.g., loopback or
// unrailed hosts).
inline constexpr int kUnknownNumaNode = -1;

// Sentinel indicating no CPU core is assigned (leave the thread unpinned).
inline constexpr int kUnpinnedCpu = -1;

// Returns the sorted list of logical CPU IDs the calling thread is allowed to
// run on according to `sched_getaffinity`.
std::vector<int> GetAllowedCpus();

// Returns the sorted list of logical CPU IDs on the given NUMA node that the
// calling thread is allowed to run on. Returns an empty list if the node is
// negative or unavailable.
std::vector<int> GetNumaCpus(int numa_node);

// Pins the calling thread to the given logical CPU core. Negative values leave
// thread affinity unchanged and succeed.
absl::Status PinCurrentThreadToCpu(int cpu_id);

// Pins the calling thread to the given set of logical CPU cores. An empty span
// leaves thread affinity unchanged and succeeds.
absl::Status PinCurrentThreadToCpuSet(absl::Span<const int> cpus);

}  // namespace peregrine::internal

#endif  // PEREGRINE_SRC_INTERNAL_LIB_NUMA_H_
