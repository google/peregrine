#include "peregrine/test/cluster/node/flags.h"

#include <sys/socket.h>

#include "gtest/gtest.h"
#include "absl/flags/flag.h"
#include "absl/time/time.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/util/nic.h"
#include "peregrine/test/cluster/node/config.h"

namespace peregrine::cluster {
namespace {

TEST(FlagsTest, ValidateIpAllowsLoopbackAndRejectsWildcardOrUnknown) {
  auto v4_loop = ValidateIp("127.0.0.1");
  ASSERT_TRUE(v4_loop.ok());
  EXPECT_EQ(*v4_loop, "127.0.0.1");

  auto v6_loop = ValidateIp("::1");
  ASSERT_TRUE(v6_loop.ok());
  EXPECT_EQ(*v6_loop, "::1");

  EXPECT_FALSE(ValidateIp("").ok());
  EXPECT_FALSE(ValidateIp("0.0.0.0").ok());
  EXPECT_FALSE(ValidateIp("::").ok());
  EXPECT_FALSE(ValidateIp("203.0.113.254").ok());
}

TEST(FlagsTest, ParseTransportFlagAndResolveBindIp) {
  auto any = ParseTransportFlag(" any ");
  ASSERT_TRUE(any.ok()) << any.status();
  EXPECT_EQ(*any, TransportType::kAny);

  auto tcp = ParseTransportFlag("TCP");
  ASSERT_TRUE(tcp.ok()) << tcp.status();
  EXPECT_EQ(*tcp, TransportType::kTcp);

  auto rdma = ParseTransportFlag("rdma");
  ASSERT_TRUE(rdma.ok()) << rdma.status();
  EXPECT_EQ(*rdma, TransportType::kRdma);

  EXPECT_FALSE(ParseTransportFlag("udp").ok());

  auto loop = ResolveBindIp(" 127.0.0.1 ", TransportType::kTcp);
  ASSERT_TRUE(loop.ok()) << loop.status();
  EXPECT_EQ(*loop, "127.0.0.1");
  EXPECT_FALSE(ResolveBindIp("0.0.0.0", TransportType::kTcp).ok());

  if (util::TestOnly_PickOneNonLoopbackIpAddr(AF_UNSPEC).has_value()) {
    auto auto_ip = ResolveBindIp("auto", TransportType::kTcp);
    ASSERT_TRUE(auto_ip.ok()) << auto_ip.status();
    EXPECT_NE(*auto_ip, "127.0.0.1");
    EXPECT_NE(*auto_ip, "::1");
  }
}

TEST(FlagsTest, ReadNodeConfigParsesFlags) {
  absl::SetFlag(&FLAGS_ip, "127.0.0.1");
  absl::SetFlag(&FLAGS_num_instances, 16);
  absl::SetFlag(&FLAGS_node_index, 2);
  absl::SetFlag(&FLAGS_base_control_port, 20000);
  absl::SetFlag(&FLAGS_transport, "tcp");
  absl::SetFlag(&FLAGS_conn, 1);
  absl::SetFlag(&FLAGS_workload, "serial_fixed_write");
  absl::SetFlag(&FLAGS_targets, "127.0.0.1:10000@123456");
  absl::SetFlag(&FLAGS_traffic_pattern, "round_robin");
  absl::SetFlag(&FLAGS_num_xfers, 5);
  absl::SetFlag(&FLAGS_cpu_affinity, "numa:0");

  auto cfg = ReadNodeConfig();
  ASSERT_TRUE(cfg.ok()) << cfg.status();
  EXPECT_EQ(cfg->ip, "127.0.0.1");
  EXPECT_EQ(cfg->num_instances, 16);
  EXPECT_EQ(cfg->node_index, 2);
  EXPECT_EQ(cfg->base_control_port, 20000);
  EXPECT_EQ(cfg->traffic_pattern, TrafficPattern::kRoundRobin);
  EXPECT_EQ(cfg->num_xfers, 5);
  EXPECT_EQ(cfg->cpu_affinity, "numa:0");
  ASSERT_EQ(cfg->targets.size(), 1);
  EXPECT_EQ(cfg->targets[0].endpoint, "127.0.0.1:10000");
  EXPECT_EQ(cfg->targets[0].raddr, 123456);

  absl::SetFlag(&FLAGS_cpu_affinity, "invalid_affinity");
  EXPECT_FALSE(ReadNodeConfig().ok());
  absl::SetFlag(&FLAGS_cpu_affinity, "");
}

TEST(FlagsTest, ReadNodeConfigParsesAndValidatesTraceFlags) {
  auto default_cfg = ReadNodeConfig();
  ASSERT_TRUE(default_cfg.ok()) << default_cfg.status();
  EXPECT_EQ(default_cfg->trace_every_n, 0);
  EXPECT_EQ(default_cfg->trace_dir, "/tmp");

  absl::SetFlag(&FLAGS_trace_every_n, 4);
  absl::SetFlag(&FLAGS_trace_dir, "  /var/tmp/pg_traces  ");
  auto custom_cfg = ReadNodeConfig();
  ASSERT_TRUE(custom_cfg.ok()) << custom_cfg.status();
  EXPECT_EQ(custom_cfg->trace_every_n, 4);
  EXPECT_EQ(custom_cfg->trace_dir, "/var/tmp/pg_traces");

  absl::SetFlag(&FLAGS_trace_dir, "   ");
  EXPECT_FALSE(ReadNodeConfig().ok());
}

TEST(FlagsTest, ParseRoleFlag) {
  auto empty = ParseRoleFlag("");
  ASSERT_TRUE(empty.ok()) << empty.status();
  EXPECT_EQ(*empty, NodeRole::kOrchestrated);

  auto server = ParseRoleFlag("  Server ");
  ASSERT_TRUE(server.ok()) << server.status();
  EXPECT_EQ(*server, NodeRole::kServer);

  auto client = ParseRoleFlag("CLIENT");
  ASSERT_TRUE(client.ok()) << client.status();
  EXPECT_EQ(*client, NodeRole::kClient);

  EXPECT_FALSE(ParseRoleFlag("worker").ok());
}

TEST(FlagsTest, ReadNodeConfigP2PValidation) {
  absl::SetFlag(&FLAGS_ip, "127.0.0.1");
  absl::SetFlag(&FLAGS_trace_every_n, 0);
  absl::SetFlag(&FLAGS_trace_dir, "/tmp");
  absl::SetFlag(&FLAGS_targets, "");
  absl::SetFlag(&FLAGS_role, "client");
  absl::SetFlag(&FLAGS_peer, "127.0.0.1");
  absl::SetFlag(&FLAGS_app_control_port, 19000);
  absl::SetFlag(&FLAGS_p2p_connect_timeout, absl::Seconds(30));

  auto ok_client = ReadNodeConfig();
  ASSERT_TRUE(ok_client.ok()) << ok_client.status();
  EXPECT_EQ(ok_client->role, NodeRole::kClient);
  EXPECT_EQ(ok_client->p2p.peer, "127.0.0.1");
  EXPECT_EQ(ok_client->p2p.app_control_port, 19000);
  EXPECT_EQ(ok_client->p2p.connect_timeout, absl::Seconds(30));

  absl::SetFlag(&FLAGS_peer, "");
  EXPECT_FALSE(ReadNodeConfig().ok());
  absl::SetFlag(&FLAGS_peer, "127.0.0.1");

  absl::SetFlag(&FLAGS_app_control_port, 0);
  EXPECT_FALSE(ReadNodeConfig().ok());
  absl::SetFlag(&FLAGS_app_control_port, 19000);

  absl::SetFlag(&FLAGS_p2p_connect_timeout, absl::ZeroDuration());
  EXPECT_FALSE(ReadNodeConfig().ok());
  absl::SetFlag(&FLAGS_p2p_connect_timeout, absl::Seconds(60));

  absl::SetFlag(&FLAGS_targets, "127.0.0.1:10000@123456");
  EXPECT_FALSE(ReadNodeConfig().ok());
  absl::SetFlag(&FLAGS_targets, "");

  absl::SetFlag(&FLAGS_role, "server");
  EXPECT_FALSE(ReadNodeConfig().ok());  // --peer set on server role.
  absl::SetFlag(&FLAGS_peer, "");
  EXPECT_TRUE(ReadNodeConfig().ok());

  absl::SetFlag(&FLAGS_role, "");
}

}  // namespace
}  // namespace peregrine::cluster
