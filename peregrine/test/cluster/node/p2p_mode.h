#ifndef PEREGRINE_TEST_CLUSTER_NODE_P2P_MODE_H_
#define PEREGRINE_TEST_CLUSTER_NODE_P2P_MODE_H_

#include <cstdint>
#include <iostream>

#include "absl/functional/any_invocable.h"
#include "absl/status/statusor.h"
#include "peregrine/test/cluster/node/config.h"
#include "peregrine/test/cluster/node/metrics.h"

namespace peregrine::cluster {

// Runs a P2P server, sending targets over TCP and emitting NODE_DONE JSON.
absl::StatusOr<NodeMetricsSnapshot> RunP2PServer(
    const NodeConfig& config, std::ostream& out = std::cout,
    absl::AnyInvocable<void(uint16_t)> on_listening = nullptr);

// Runs a P2P client, fetching targets over TCP and running the workload.
absl::StatusOr<NodeMetricsSnapshot> RunP2PClient(
    const NodeConfig& config, std::ostream& out = std::cout);

}  // namespace peregrine::cluster

#endif  // PEREGRINE_TEST_CLUSTER_NODE_P2P_MODE_H_
