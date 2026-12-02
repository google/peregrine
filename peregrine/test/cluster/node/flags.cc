#include "peregrine/test/cluster/node/flags.h"

#include <sys/socket.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/time/time.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/util/ipaddr.h"
#include "peregrine/src/util/nic.h"
#include "peregrine/test/cluster/node/affinity.h"
#include "peregrine/test/cluster/node/config.h"
#include "peregrine/test/cluster/node/topology.h"
#include "peregrine/test/workloads/workload_generator.h"

ABSL_FLAG(std::string, ip, "127.0.0.1",
          "Local IP address to bind Peregrine instances to ('auto' for "
          "automatic non-loopback NIC selection, or an explicit loopback / "
          "physical NIC IP).");

ABSL_FLAG(int, num_instances, 1,
          "Number of Peregrine Transport instances to run in this process.");

ABSL_FLAG(int, node_index, 0,
          "0-based index of this node within its sender group.");

ABSL_FLAG(uint16_t, base_control_port, 10000,
          "Starting port for deterministic Peregrine gRPC control plane port "
          "assignment.");

ABSL_FLAG(std::string, transport, "tcp",
          "Transport type to use ('tcp' or 'rdma').");

ABSL_FLAG(int, conn, 1,
          "Number of data channels per peer (num_conns_per_peer).");

ABSL_FLAG(std::string, workload, "serial_fixed_write",
          "Workload generator ('serial_fixed_write' or 'kv_cache').");

ABSL_FLAG(std::string, targets, "",
          "Comma-separated list of target instances in the form "
          "'<ip>:<peregrine_port>@<raddr_uint64>' (empty for passive server "
          "nodes).");

ABSL_FLAG(std::string, traffic_pattern, "all_to_all",
          "Traffic routing pattern ('all_to_all' or 'round_robin').");

ABSL_FLAG(bool, exclude_self, false,
          "Exclude local instance's own endpoint when assigning targets.");

ABSL_FLAG(uint32_t, num_xfers, 1,
          "Number of transfer iterations per (local_instance, target) stream.");

ABSL_FLAG(bool, share_buffer, true,
          "Register one shared memory buffer across all instances in this "
          "process.");

ABSL_FLAG(std::string, cpu_affinity, "",
          "Optional CPU affinity policy ('none', 'numa:<node_id>', or explicit "
          "CPU list like '0-58,120-179').");

ABSL_FLAG(absl::Duration, metrics_interval, absl::Seconds(1),
          "Periodic sampling interval for TransportMetrics and CPU usage.");

ABSL_FLAG(uint32_t, trace_every_n, 0,
          "Sample 1 in every N Post() calls for Chrome trace export (0 "
          "disables tracing).");

ABSL_FLAG(std::string, trace_dir, "/tmp",
          "Directory where per-instance Chrome trace JSON files are written "
          "when --trace_every_n > 0.");

ABSL_FLAG(std::string, role, "",
          "Standalone P2P role: '' (default stdio orchestrated mode), "
          "'server', or 'client'.");

ABSL_FLAG(std::string, peer, "",
          "Remote P2P server IP or hostname (required when --role=client).");

ABSL_FLAG(uint16_t, app_control_port, 19000,
          "TCP port used for standalone P2P target exchange and completion "
          "handshake (--role=server|client).");

ABSL_FLAG(absl::Duration, p2p_connect_timeout, absl::Seconds(60),
          "Maximum time --role=client retries connecting to --peer on "
          "--app_control_port.");

namespace peregrine::cluster {
namespace {

absl::StatusOr<workloads::WorkloadType> ParseWorkloadFlag(
    std::string_view raw) {
  std::string_view s = absl::StripAsciiWhitespace(raw);
  if (absl::EqualsIgnoreCase(s, "serial_fixed_write")) {
    return workloads::WorkloadType::kSerialFixedWrite;
  }
  if (absl::EqualsIgnoreCase(s, "kv_cache")) {
    return workloads::WorkloadType::kKvCache;
  }
  return absl::InvalidArgumentError(
      absl::StrCat("Invalid --workload '", raw,
                   "': expected 'serial_fixed_write' or 'kv_cache'"));
}

}  // namespace

absl::StatusOr<TransportType> ParseTransportFlag(std::string_view raw) {
  std::string_view s = absl::StripAsciiWhitespace(raw);
  if (absl::EqualsIgnoreCase(s, "any")) {
    return TransportType::kAny;
  }
  if (absl::EqualsIgnoreCase(s, "tcp")) {
    return TransportType::kTcp;
  }
  if (absl::EqualsIgnoreCase(s, "rdma")) {
    return TransportType::kRdma;
  }
  return absl::InvalidArgumentError(absl::StrCat(
      "Invalid --transport '", raw, "': expected 'any', 'tcp' or 'rdma'"));
}

absl::StatusOr<std::string> ResolveBindIp(std::string_view ip,
                                          TransportType transport) {
  ip = absl::StripAsciiWhitespace(ip);
  if (absl::EqualsIgnoreCase(ip, "auto")) {
    return util::SelectAutoBindIp(util::FindRoutableIpAddrs(AF_UNSPEC),
                                  transport);
  }
  return ValidateIp(ip);
}

absl::StatusOr<std::string> ValidateIp(std::string_view ip) {
  ip = absl::StripAsciiWhitespace(ip);
  if (ip.empty()) {
    return absl::InvalidArgumentError("--ip must not be empty");
  }
  if (absl::EqualsIgnoreCase(ip, "auto")) {
    return ResolveBindIp(ip, TransportType::kAny);
  }
  const auto parsed = util::IpAddr::Create(ip);
  if (!parsed.has_value()) {
    return absl::InvalidArgumentError(
        absl::StrCat("--ip '", ip, "' is not a valid IPv4 or IPv6 address"));
  }
  if (parsed->IsZero()) {
    return absl::InvalidArgumentError(
        absl::StrCat("--ip cannot be a wildcard address ('", ip, "')"));
  }
  if (parsed->IsLoopback()) {
    return std::string(ip);
  }

  const auto nics = util::EnumerateNics();
  std::vector<std::string> available;
  for (const auto& [ifname, ips] : nics) {
    for (const auto& if_ip : ips) {
      available.push_back(absl::StrFormat("%s: %s", ifname, if_ip));
      if (if_ip == ip || util::IpAddr::Create(if_ip) == *parsed) {
        return std::string(ip);
      }
    }
  }
  return absl::InvalidArgumentError(absl::StrCat(
      "Specified --ip '", ip,
      "' does not match any local interface on this machine. Available:\n  ",
      absl::StrJoin(available, "\n  ")));
}

absl::StatusOr<NodeRole> ParseRoleFlag(std::string_view raw) {
  std::string_view s = absl::StripAsciiWhitespace(raw);
  if (s.empty()) {
    return NodeRole::kOrchestrated;
  }
  if (absl::EqualsIgnoreCase(s, "server")) {
    return NodeRole::kServer;
  }
  if (absl::EqualsIgnoreCase(s, "client")) {
    return NodeRole::kClient;
  }
  return absl::InvalidArgumentError(absl::StrCat(
      "Invalid --role '", raw, "': expected '', 'server', or 'client'"));
}

absl::StatusOr<NodeConfig> ReadNodeConfig() {
  NodeConfig cfg;

  auto transport_or = ParseTransportFlag(absl::GetFlag(FLAGS_transport));
  if (!transport_or.ok()) return transport_or.status();
  cfg.transport_type = *transport_or;

  auto ip_or = ResolveBindIp(absl::GetFlag(FLAGS_ip), cfg.transport_type);
  if (!ip_or.ok()) return ip_or.status();
  cfg.ip = std::move(*ip_or);

  cfg.num_instances = absl::GetFlag(FLAGS_num_instances);
  if (cfg.num_instances <= 0) {
    return absl::InvalidArgumentError("--num_instances must be > 0");
  }

  cfg.node_index = std::max(0, absl::GetFlag(FLAGS_node_index));
  cfg.base_control_port = absl::GetFlag(FLAGS_base_control_port);
  cfg.num_conns = std::clamp(absl::GetFlag(FLAGS_conn), 1, 100);

  auto workload_or = ParseWorkloadFlag(absl::GetFlag(FLAGS_workload));
  if (!workload_or.ok()) return workload_or.status();
  cfg.workload = *workload_or;

  auto targets_or = ParseTargets(absl::GetFlag(FLAGS_targets));
  if (!targets_or.ok()) return targets_or.status();
  cfg.targets = std::move(*targets_or);

  auto pattern_or = ParseTrafficPattern(absl::GetFlag(FLAGS_traffic_pattern));
  if (!pattern_or.ok()) return pattern_or.status();
  cfg.traffic_pattern = *pattern_or;

  cfg.exclude_self = absl::GetFlag(FLAGS_exclude_self);
  cfg.num_xfers = std::max<uint32_t>(1, absl::GetFlag(FLAGS_num_xfers));
  cfg.share_buffer = absl::GetFlag(FLAGS_share_buffer);

  auto affinity_or = ValidateCpuAffinitySpec(absl::GetFlag(FLAGS_cpu_affinity));
  if (!affinity_or.ok()) return affinity_or.status();
  cfg.cpu_affinity = std::move(*affinity_or);

  cfg.metrics_interval = absl::GetFlag(FLAGS_metrics_interval);
  cfg.trace_every_n = absl::GetFlag(FLAGS_trace_every_n);
  cfg.trace_dir =
      std::string(absl::StripAsciiWhitespace(absl::GetFlag(FLAGS_trace_dir)));
  if (cfg.trace_every_n > 0 && cfg.trace_dir.empty()) {
    return absl::InvalidArgumentError(
        "--trace_dir must not be empty when --trace_every_n > 0");
  }

  auto role = ParseRoleFlag(absl::GetFlag(FLAGS_role));
  if (!role.ok()) return role.status();
  cfg.role = *role;

  cfg.p2p.peer =
      std::string(absl::StripAsciiWhitespace(absl::GetFlag(FLAGS_peer)));
  cfg.p2p.app_control_port = absl::GetFlag(FLAGS_app_control_port);
  cfg.p2p.connect_timeout = absl::GetFlag(FLAGS_p2p_connect_timeout);

  if (cfg.role != NodeRole::kOrchestrated && !cfg.targets.empty()) {
    return absl::InvalidArgumentError(
        "--targets is only supported in orchestrated mode (--role='')");
  }
  if (cfg.role != NodeRole::kClient && !cfg.p2p.peer.empty()) {
    return absl::InvalidArgumentError(
        "--peer is only supported when --role=client");
  }
  if (cfg.role == NodeRole::kClient) {
    if (cfg.p2p.peer.empty()) {
      return absl::InvalidArgumentError(
          "--peer must be specified when --role=client");
    }
    if (cfg.p2p.app_control_port == 0) {
      return absl::InvalidArgumentError(
          "--app_control_port must be > 0 when --role=client");
    }
    if (cfg.p2p.connect_timeout <= absl::ZeroDuration()) {
      return absl::InvalidArgumentError(
          "--p2p_connect_timeout must be > 0 when --role=client");
    }
  }
  return cfg;
}

}  // namespace peregrine::cluster
