#include "peregrine/test/cluster/node/p2p_mode.h"

#include <sys/socket.h>

#include <cstdint>
#include <memory>
#include <sstream>
#include <string>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "peregrine/src/util/thread.h"
#include "peregrine/src/util/util.h"
#include "peregrine/test/cluster/node/config.h"
#include "peregrine/test/cluster/node/control_channel.h"
#include "peregrine/test/cluster/node/metrics.h"
#include "peregrine/test/workloads/serial_fixed_write.h"

namespace peregrine::cluster {
namespace {

using ::testing::HasSubstr;

NodeConfig MakeLoopbackConfig(int num_instances, uint16_t base_port,
                              uint32_t num_xfers = 2,
                              uint64_t xfer_size = 4096) {
  NodeConfig cfg;
  cfg.ip = "127.0.0.1";
  cfg.num_instances = num_instances;
  cfg.base_control_port = base_port;
  cfg.num_conns = 1;
  cfg.num_xfers = num_xfers;
  cfg.share_buffer = true;
  cfg.workload_generator =
      std::make_shared<workloads::SerialFixedWrite>(xfer_size);
  return cfg;
}

TEST(P2PModeTest, ClientValidationErrors) {
  NodeConfig missing_peer = MakeLoopbackConfig(1, /*base_port=*/0);
  missing_peer.role = NodeRole::kClient;
  missing_peer.p2p.peer = "";
  missing_peer.p2p.app_control_port = 19000;
  EXPECT_EQ(RunP2PClient(missing_peer).status().code(),
            absl::StatusCode::kInvalidArgument);

  NodeConfig zero_port = MakeLoopbackConfig(1, /*base_port=*/0);
  zero_port.role = NodeRole::kClient;
  zero_port.p2p.peer = "127.0.0.1";
  zero_port.p2p.app_control_port = 0;
  EXPECT_EQ(RunP2PClient(zero_port).status().code(),
            absl::StatusCode::kInvalidArgument);
}

TEST(P2PModeTest, EndToEndFanInAndFanOut) {
  // 2 client instances -> 3 server instances (all_to_all = 6 streams).
  NodeConfig server_cfg = MakeLoopbackConfig(3, /*base_port=*/0);
  server_cfg.role = NodeRole::kServer;
  server_cfg.p2p.app_control_port = 0;  // Ephemeral port.

  absl::Notification listening;
  uint16_t bound_port = 0;
  std::ostringstream server_out;
  absl::StatusOr<NodeMetricsSnapshot> server_res;

  util::Thread server_thread([&]() {
    server_res =
        RunP2PServer(server_cfg, server_out, [&](uint16_t port) {
          bound_port = port;
          listening.Notify();
        });
    if (!listening.HasBeenNotified()) listening.Notify();
  });

  listening.WaitForNotification();
  if (bound_port == 0) {
    server_thread.join();
    FAIL() << "P2P server failed before listening: " << server_res.status();
  }

  NodeConfig client_cfg =
      MakeLoopbackConfig(2, /*base_port=*/0, /*num_xfers=*/2,
                         /*xfer_size=*/2048);
  client_cfg.role = NodeRole::kClient;
  client_cfg.p2p.peer = "127.0.0.1";
  client_cfg.p2p.app_control_port = bound_port;
  client_cfg.p2p.connect_timeout = absl::Seconds(10);

  std::ostringstream client_out;
  auto client_res = RunP2PClient(client_cfg, client_out);
  server_thread.join();

  ASSERT_TRUE(client_res.ok()) << client_res.status();
  ASSERT_TRUE(server_res.ok()) << server_res.status();
  EXPECT_EQ(client_res->transport.write.errors, 0);
  // 2 clients * 3 servers * 2 xfers * 2048 bytes = 24576 bytes.
  EXPECT_GE(client_res->transport.write.bytes, 2 * 3 * 2 * 2048);
  EXPECT_THAT(client_out.str(), HasSubstr(std::string(kNodeDonePrefix)));
  EXPECT_THAT(server_out.str(), HasSubstr(std::string(kNodeDonePrefix)));
}

TEST(P2PModeTest, ClientRetriesUntilServerStarts) {
  const uint16_t control_port = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(control_port, 0);

  NodeConfig server_cfg = MakeLoopbackConfig(1, /*base_port=*/0);
  server_cfg.role = NodeRole::kServer;
  server_cfg.p2p.app_control_port = control_port;

  std::ostringstream server_out;
  absl::StatusOr<NodeMetricsSnapshot> server_res;
  util::Thread server_thread([&]() {
    // Delay server startup so the client exercises its retry loop.
    absl::SleepFor(absl::Milliseconds(150));
    server_res = RunP2PServer(server_cfg, server_out);
  });

  NodeConfig client_cfg =
      MakeLoopbackConfig(1, /*base_port=*/0, /*num_xfers=*/1,
                         /*xfer_size=*/1024);
  client_cfg.role = NodeRole::kClient;
  client_cfg.p2p.peer = "127.0.0.1";
  client_cfg.p2p.app_control_port = control_port;
  client_cfg.p2p.connect_timeout = absl::Seconds(10);

  std::ostringstream client_out;
  auto client_res = RunP2PClient(client_cfg, client_out);
  server_thread.join();

  ASSERT_TRUE(client_res.ok()) << client_res.status();
  ASSERT_TRUE(server_res.ok()) << server_res.status();
  EXPECT_EQ(client_res->transport.write.errors, 0);
}

TEST(P2PModeTest, ClientTimesOutWhenServerUnreachable) {
  const uint16_t unused_port = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(unused_port, 0);

  NodeConfig client_cfg = MakeLoopbackConfig(1, /*base_port=*/0);
  client_cfg.role = NodeRole::kClient;
  client_cfg.p2p.peer = "127.0.0.1";
  client_cfg.p2p.app_control_port = unused_port;
  client_cfg.p2p.connect_timeout = absl::Milliseconds(150);

  std::ostringstream client_out;
  auto client_res = RunP2PClient(client_cfg, client_out);
  EXPECT_EQ(client_res.status().code(), absl::StatusCode::kDeadlineExceeded);
}

}  // namespace
}  // namespace peregrine::cluster
