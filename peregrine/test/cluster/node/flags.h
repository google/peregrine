#ifndef PEREGRINE_TEST_CLUSTER_NODE_FLAGS_H_
#define PEREGRINE_TEST_CLUSTER_NODE_FLAGS_H_

#include <cstdint>
#include <string>
#include <string_view>

#include "absl/flags/declare.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/test/cluster/node/config.h"

ABSL_DECLARE_FLAG(std::string, ip);
ABSL_DECLARE_FLAG(int, num_instances);
ABSL_DECLARE_FLAG(int, node_index);
ABSL_DECLARE_FLAG(uint16_t, base_control_port);
ABSL_DECLARE_FLAG(std::string, transport);
ABSL_DECLARE_FLAG(int, conn);
ABSL_DECLARE_FLAG(std::string, workload);
ABSL_DECLARE_FLAG(std::string, targets);
ABSL_DECLARE_FLAG(std::string, traffic_pattern);
ABSL_DECLARE_FLAG(bool, exclude_self);
ABSL_DECLARE_FLAG(uint32_t, num_xfers);
ABSL_DECLARE_FLAG(bool, share_buffer);
ABSL_DECLARE_FLAG(std::string, cpu_affinity);
ABSL_DECLARE_FLAG(absl::Duration, metrics_interval);
ABSL_DECLARE_FLAG(uint32_t, trace_every_n);
ABSL_DECLARE_FLAG(std::string, trace_dir);
ABSL_DECLARE_FLAG(std::string, role);
ABSL_DECLARE_FLAG(std::string, peer);
ABSL_DECLARE_FLAG(uint16_t, app_control_port);
ABSL_DECLARE_FLAG(absl::Duration, p2p_connect_timeout);

namespace peregrine::cluster {

absl::StatusOr<TransportType> ParseTransportFlag(std::string_view raw);

// Parses `--role` ("", "server", "client", case-insensitive).
absl::StatusOr<NodeRole> ParseRoleFlag(std::string_view raw);

// Resolves ip ("auto" or an explicit local numeric IP) for transport.
absl::StatusOr<std::string> ResolveBindIp(std::string_view ip,
                                          TransportType transport);

// Validates that `ip` is a non-empty, non-wildcard address belonging to a
// local network interface (including loopback `127.0.0.1` and `::1`).
absl::StatusOr<std::string> ValidateIp(std::string_view ip);

// Reads and validates CLI flags into a `NodeConfig`.
absl::StatusOr<NodeConfig> ReadNodeConfig();

}  // namespace peregrine::cluster

#endif  // PEREGRINE_TEST_CLUSTER_NODE_FLAGS_H_
