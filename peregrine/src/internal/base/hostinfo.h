#ifndef PEREGRINE_SRC_INTERNAL_BASE_HOSTINFO_H_
#define PEREGRINE_SRC_INTERNAL_BASE_HOSTINFO_H_

#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "absl/types/span.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/nicinfo.h"
#include "peregrine/src/internal/nic/nic_inventory.h"

namespace peregrine::internal {

// This struct represents the host information.
// It is thread-compatible and but not thread-safe.
struct HostInfo {
  Endpoint control_plane_listener;
  std::vector<NicInfo> data_plane_listeners;

  // TCP and RDMA NICs on the host, which peers use to choose connections by
  // rail and NUMA locality. Empty if the host does not publish its NIC
  // topology.
  std::vector<nic::TcpNic> tcp_nics;
  std::vector<nic::RdmaNic> rdma_nics;

  // Parses and creates host info from a string.
  // Returns invalid host info if the string parsing fails.
  static HostInfo Create(std::string_view s);

  // Populates empty `tcp_nics` / `rdma_nics` fields from local NIC discovery,
  // filtered by `allowed_devices` (empty allows all devices). Uses loopback
  // discovery when `control_plane_listener` is a loopback address.
  void PopulateNicInventory(absl::Span<const std::string> allowed_devices = {});

  // Returns true iff all endpoints and RDMA interfaces are valid.
  bool IsValid() const;

  // Same as `IsValid()`, except that the control plane port may still be zero.
  bool IsDataPlaneValid() const;

  // Returns a string representation of the host info.
  std::string ToString() const;

  bool operator==(const HostInfo& other) const = default;
};

inline std::ostream& operator<<(std::ostream& os, const HostInfo& h) {
  return os << h.ToString();
}

}  // namespace peregrine::internal

#endif  // PEREGRINE_SRC_INTERNAL_BASE_HOSTINFO_H_
