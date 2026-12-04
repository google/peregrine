#ifndef PEREGRINE_TEST_CLUSTER_NODE_CONFIG_H_
#define PEREGRINE_TEST_CLUSTER_NODE_CONFIG_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "absl/time/time.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/test/workloads/workload_generator.h"

namespace peregrine::cluster {

// Supported cluster traffic routing patterns.
enum class TrafficPattern {
  kAllToAll,
  kRoundRobin,
};

// Execution mode for the cluster `:node` binary.
enum class NodeRole {
  // Default stdin/stdout orchestrated mode (used by bipartite_runner).
  kOrchestrated,
  // Standalone P2P server: advertises targets over TCP and waits for DONE.
  kServer,
  // Standalone P2P client: fetches targets over TCP and runs the workload.
  kClient,
};

// Standalone P2P settings for non-SSH/orchestrator setups (e.g., GKE pods).
struct P2PConfig {
  // Remote server IP or hostname (required when NodeConfig::role == kClient).
  std::string peer;
  // TCP port for P2P handshake (0 binds an ephemeral port on the server).
  uint16_t app_control_port = 19000;
  // Maximum time a P2P client retries connecting to the server's control port.
  absl::Duration connect_timeout = absl::Seconds(60);
};

// Remote Peregrine instance target endpoint and registered buffer address.
struct PeerTarget {
  std::string endpoint;
  uint64_t raddr = 0;

  friend bool operator==(const PeerTarget& a, const PeerTarget& b) {
    return a.endpoint == b.endpoint && a.raddr == b.raddr;
  }
};

// Configuration for a single cluster node process (running 1..P instances).
struct NodeConfig {
  std::string ip = "127.0.0.1";
  TransportType transport_type = TransportType::kTcp;
  std::vector<std::string> allowed_devices;
  int num_instances = 1;
  int node_index = 0;
  uint16_t base_control_port = 10000;
  int num_conns = 1;
  workloads::WorkloadType workload = workloads::WorkloadType::kSerialFixedWrite;
  // Optional pre-constructed workload generator (used in flag-free unit tests;
  // when null, ClusterNode instantiates from `workload` via CreateWorkload()).
  std::shared_ptr<const workloads::WorkloadGenerator> workload_generator =
      nullptr;
  std::vector<PeerTarget> targets;
  TrafficPattern traffic_pattern = TrafficPattern::kAllToAll;
  bool exclude_self = false;
  uint32_t num_xfers = 1;
  // When positive, each stream keeps issuing transfers until this much time
  // has passed since the workload started, and `num_xfers` is ignored.
  absl::Duration duration = absl::ZeroDuration();
  bool share_buffer = true;
  std::string cpu_affinity;
  absl::Duration metrics_interval = absl::Seconds(1);
  uint32_t trace_every_n = 0;
  std::string trace_dir = "/tmp";
  NodeRole role = NodeRole::kOrchestrated;
  P2PConfig p2p;
};

}  // namespace peregrine::cluster

#endif  // PEREGRINE_TEST_CLUSTER_NODE_CONFIG_H_
