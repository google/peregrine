#include "peregrine/src/internal/control/control.h"

#include <sys/socket.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "grpcpp/security/credentials.h"
#include "grpcpp/security/server_credentials.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/nicinfo.h"
#include "peregrine/src/internal/control/grpc_server.h"
#include "peregrine/src/internal/control/message.h"
#include "peregrine/src/internal/control/message.pb.h"
#include "peregrine/src/internal/control/message_internal.pb.h"
#include "peregrine/src/internal/socket/psp/psp.h"
#include "peregrine/src/util/thread.h"
#include "peregrine/src/util/util.h"

namespace peregrine::internal::testing {
namespace {

using ::absl::StatusCode::kInternal;
using ::absl::StatusCode::kInvalidArgument;
using ::absl::StatusCode::kUnavailable;
using ::absl::StatusCode::kUnimplemented;
using ::absl_testing::StatusIs;

class ControlTest : public ::testing::Test {
 protected:
  ControlTest()
      : config_({.num_conns_per_peer = 1}),
        creds_a_({.server_creds = grpc::InsecureServerCredentials(),
                  .client_creds = grpc::InsecureChannelCredentials()}),
        creds_b_({.server_creds = grpc::InsecureServerCredentials(),
                  .client_creds = grpc::InsecureChannelCredentials()}) {}

 protected:
  Config config_;
  const SecurityCredentials creds_a_;
  const SecurityCredentials creds_b_;
};

TEST_F(ControlTest, GetPeerHostInfoSuccess) {
  const uint16_t port_a = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(port_a, 0);
  HostInfo host_a = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_a)),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20001")},
  };

  const uint16_t port_b = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(port_b, 0);
  HostInfo host_b = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_b)),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20002")},
  };

  auto ctrl_a = Control::Create(config_, host_a, creds_a_);
  ASSERT_NE(ctrl_a, nullptr);
  ASSERT_TRUE(ctrl_a->Start());

  auto ctrl_b = Control::Create(config_, host_b, creds_b_);
  ASSERT_NE(ctrl_b, nullptr);
  ASSERT_TRUE(ctrl_b->Start());

  // 1. Node A dynamically resolves Node B via gRPC slow-path (cache miss).
  auto resolved_b_or = ctrl_a->GetPeerHostInfo(host_b.control_plane_listener);
  ASSERT_TRUE(resolved_b_or.ok()) << resolved_b_or.status();
  EXPECT_EQ(resolved_b_or->control_plane_listener,
            host_b.control_plane_listener);
  ASSERT_EQ(resolved_b_or->data_plane_listeners.size(), 1);
  EXPECT_EQ(resolved_b_or->data_plane_listeners[0],
            host_b.data_plane_listeners[0]);

  // 2. Node A re-resolves Node B via cache fast-path.
  auto cached_b_or = ctrl_a->GetPeerHostInfo(host_b.control_plane_listener);
  ASSERT_TRUE(cached_b_or.ok()) << cached_b_or.status();
  EXPECT_EQ(cached_b_or->control_plane_listener, host_b.control_plane_listener);
  ASSERT_EQ(cached_b_or->data_plane_listeners.size(), 1);
  EXPECT_EQ(cached_b_or->data_plane_listeners[0],
            host_b.data_plane_listeners[0]);

  // 3. Node B automatically cached Node A from the inbound gRPC request.
  auto cached_a_or = ctrl_b->GetPeerHostInfo(host_a.control_plane_listener);
  ASSERT_TRUE(cached_a_or.ok()) << cached_a_or.status();
  EXPECT_EQ(cached_a_or->control_plane_listener, host_a.control_plane_listener);
  ASSERT_EQ(cached_a_or->data_plane_listeners.size(), 1);
  EXPECT_EQ(cached_a_or->data_plane_listeners[0],
            host_a.data_plane_listeners[0]);
}

TEST_F(ControlTest, InvalidatePeerHostInfoRefetchesUpdatedHostInfo) {
  const uint16_t port_a = util::FindFreePort(AF_INET, /*tcp=*/true);
  const uint16_t port_b = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(port_a, 0);
  ASSERT_GT(port_b, 0);

  HostInfo host_a = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_a)),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20001")},
  };
  const Endpoint peer_b = Endpoint::Create(absl::StrCat("127.0.0.1:", port_b));
  HostInfo host_b_old = {
      .control_plane_listener = peer_b,
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20002")},
  };

  auto ctrl_a = Control::Create(config_, host_a, creds_a_);
  ASSERT_NE(ctrl_a, nullptr);
  ASSERT_TRUE(ctrl_a->Start());

  // Invalidating an unknown or invalid peer is a safe no-op.
  ctrl_a->InvalidatePeerHostInfo(Endpoint());
  ctrl_a->InvalidatePeerHostInfo(peer_b);

  {
    auto ctrl_b_old = Control::Create(config_, host_b_old, creds_b_);
    ASSERT_NE(ctrl_b_old, nullptr);
    ASSERT_TRUE(ctrl_b_old->Start());

    auto resolved = ctrl_a->GetPeerHostInfo(peer_b);
    ASSERT_TRUE(resolved.ok()) << resolved.status();
    EXPECT_EQ(resolved->data_plane_listeners, host_b_old.data_plane_listeners);
  }

  // Restart Node B on the same control-plane port with a new data-plane port.
  HostInfo host_b_new = {
      .control_plane_listener = peer_b,
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20003")},
  };
  auto ctrl_b_new = Control::Create(config_, host_b_new, creds_b_);
  ASSERT_NE(ctrl_b_new, nullptr);
  ASSERT_TRUE(ctrl_b_new->Start());

  // Before invalidation, the cached entry still returns the old listener.
  auto stale = ctrl_a->GetPeerHostInfo(peer_b);
  ASSERT_TRUE(stale.ok()) << stale.status();
  EXPECT_EQ(stale->data_plane_listeners, host_b_old.data_plane_listeners);

  // After invalidation, the lookup re-fetches over gRPC and sees the new port.
  ctrl_a->InvalidatePeerHostInfo(peer_b);
  auto refreshed = ctrl_a->GetPeerHostInfo(peer_b);
  ASSERT_TRUE(refreshed.ok()) << refreshed.status();
  EXPECT_EQ(refreshed->data_plane_listeners, host_b_new.data_plane_listeners);
}

TEST_F(ControlTest, InvalidateDuringInFlightLookupSkipsStaleCacheInsert) {
  const uint16_t port_a = util::FindFreePort(AF_INET, /*tcp=*/true);
  const uint16_t port_b = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(port_a, 0);
  ASSERT_GT(port_b, 0);

  HostInfo host_a = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_a)),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20001")},
  };
  const Endpoint peer_b = Endpoint::Create(absl::StrCat("127.0.0.1:", port_b));
  const HostInfo host_b_old = {
      .control_plane_listener = peer_b,
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20002")},
  };
  const HostInfo host_b_new = {
      .control_plane_listener = peer_b,
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20003")},
  };

  absl::Notification first_rpc_started;
  absl::Notification release_first_rpc;
  std::atomic<int> rpc_count{0};

  auto server_or = GrpcServer::Create(
      peer_b, creds_b_.server_creds,
      [&](const proto::ReqMsg&, proto::RespMsg* resp) -> absl::Status {
        const int call = rpc_count.fetch_add(1, std::memory_order_relaxed);
        if (call == 0) {
          first_rpc_started.Notify();
          release_first_rpc.WaitForNotification();
          if (!Message::Serialize(host_b_old, *resp->mutable_host_info())) {
            return absl::InternalError("serialize old host info");
          }
          return absl::OkStatus();
        }
        if (!Message::Serialize(host_b_new, *resp->mutable_host_info())) {
          return absl::InternalError("serialize new host info");
        }
        return absl::OkStatus();
      });
  ASSERT_TRUE(server_or.ok()) << server_or.status();

  auto ctrl_a = Control::Create(config_, host_a, creds_a_);
  ASSERT_NE(ctrl_a, nullptr);
  ASSERT_TRUE(ctrl_a->Start());

  absl::StatusOr<HostInfo> first_result;
  util::Jthread lookup_thread(
      [&] { first_result = ctrl_a->GetPeerHostInfo(peer_b); });
  absl::Cleanup release_guard = [&] {
    if (!release_first_rpc.HasBeenNotified()) release_first_rpc.Notify();
  };

  ASSERT_TRUE(first_rpc_started.WaitForNotificationWithTimeout(
      absl::Seconds(10)));
  ctrl_a->InvalidatePeerHostInfo(peer_b);
  release_first_rpc.Notify();
  lookup_thread.join();

  // The in-flight lookup still returns its result, but must not cache it.
  ASSERT_TRUE(first_result.ok()) << first_result.status();
  EXPECT_EQ(first_result->data_plane_listeners, host_b_old.data_plane_listeners);

  auto second_result = ctrl_a->GetPeerHostInfo(peer_b);
  ASSERT_TRUE(second_result.ok()) << second_result.status();
  EXPECT_EQ(second_result->data_plane_listeners,
            host_b_new.data_plane_listeners);
  EXPECT_EQ(rpc_count.load(), 2);
}

TEST_F(ControlTest, GetPeerHostInfoFailure) {
  const uint16_t port = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(port, 0);
  HostInfo self = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port)),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20001")},
  };
  auto ctrl = Control::Create(config_, self, creds_a_);
  ASSERT_NE(ctrl, nullptr);
  ASSERT_TRUE(ctrl->Start());

  // Uninitialized or Zero-Value Endpoints trigger an error.
  const Endpoint invalid_peer;
  auto fail_or = ctrl->GetPeerHostInfo(invalid_peer);
  EXPECT_FALSE(fail_or.ok());
  EXPECT_EQ(fail_or.status().code(), kInvalidArgument);

  // Non-existent peer endpoint triggers an unavailable error over gRPC.
  const uint16_t unused_port = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(unused_port, 0);
  const Endpoint unreachable_peer =
      Endpoint::Create(absl::StrCat("127.0.0.1:", unused_port));
  auto unreachable_or = ctrl->GetPeerHostInfo(unreachable_peer);
  EXPECT_FALSE(unreachable_or.ok());
  EXPECT_EQ(unreachable_or.status().code(), kUnavailable);
}

TEST_F(ControlTest, CreateFailsOnNonLocalAddress) {
  // 192.0.2.1 (TEST-NET-1) is not assigned to any local interface.
  HostInfo self = {
      .control_plane_listener = Endpoint::Create("192.0.2.1:0"),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20001")},
  };
  EXPECT_EQ(Control::Create(config_, self, creds_a_), nullptr);
}

TEST_F(ControlTest, CreateBindsPortAndRejectsRpcsUntilStart) {
  HostInfo server_host = {
      .control_plane_listener = Endpoint::Create("127.0.0.1:0"),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20001")},
  };
  auto server = Control::Create(config_, server_host, creds_a_);
  ASSERT_NE(server, nullptr);
  EXPECT_GT(server_host.control_plane_listener.Port(), 0);

  HostInfo client_host = {
      .control_plane_listener = Endpoint::Create("127.0.0.1:0"),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20002")},
  };
  auto client = Control::Create(config_, client_host, creds_b_);
  ASSERT_NE(client, nullptr);

  // Before Start(), incoming RPCs must be rejected with UNAVAILABLE.
  auto before = client->GetPeerHostInfo(server_host.control_plane_listener);
  EXPECT_FALSE(before.ok());
  EXPECT_EQ(before.status().code(), kUnavailable);

  ASSERT_TRUE(server->Start());
  auto after = client->GetPeerHostInfo(server_host.control_plane_listener);
  ASSERT_TRUE(after.ok()) << after.status();
  EXPECT_EQ(*after, server_host);
}

TEST_F(ControlTest, ExchangePspTokensSuccess) {
  config_.require_dataplane_encryption = true;
  const uint16_t port_a = util::FindFreePort(AF_INET, /*tcp=*/true);
  const uint16_t port_b = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(port_a, 0);
  ASSERT_GT(port_b, 0);

  HostInfo host_a = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_a)),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20001")},
  };
  HostInfo host_b = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_b)),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20002")},
  };

  auto ctrl_a = Control::Create(config_, host_a, creds_a_);
  ASSERT_NE(ctrl_a, nullptr);
  ASSERT_TRUE(ctrl_a->Start());

  auto ctrl_b = Control::Create(config_, host_b, creds_b_);
  ASSERT_NE(ctrl_b, nullptr);

  const PspToken self_token(Spi(1), Gen(9), {0xbe, 0xef});
  const PspToken expected_peer_token(Spi(2), Gen(9), {0xfe, 0xef});
  const Endpoint peer_target = Endpoint::Create("127.0.0.1:20002");

  ctrl_b->SetPspTcpHandler(
      [&](const PspToken& peer_token, const Endpoint& self_target) {
        return expected_peer_token;
      });
  ASSERT_TRUE(ctrl_b->Start());

  auto server_token = ctrl_a->ExchangePspTokens(self_token, peer_target,
                                                host_b.control_plane_listener);
  ASSERT_TRUE(server_token.ok()) << server_token.status();
  EXPECT_EQ(server_token->spi, expected_peer_token.spi);
  EXPECT_EQ(server_token->key, expected_peer_token.key);
}

TEST_F(ControlTest, ExchangePspTokenErrors) {
  const uint16_t port_a = util::FindFreePort(AF_INET, /*tcp=*/true);
  const uint16_t port_b = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(port_a, 0);
  ASSERT_GT(port_b, 0);

  HostInfo host_a = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_a)),
      .data_plane_listeners = {NicInfo::Create("eth0/ip/127.0.0.1:20001")},
  };
  HostInfo host_b = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_b)),
      .data_plane_listeners = {NicInfo::Create("eth0/ip/127.0.0.1:20002")},
  };

  const PspToken self_token{Spi(1), Gen(9), {0xbe, 0xef}};
  const Endpoint peer_target = Endpoint::Create("127.0.0.1:20002");

  // 1. Client-side argument validation.
  auto ctrl_a = Control::Create(config_, host_a, creds_a_);
  ASSERT_NE(ctrl_a, nullptr);
  ASSERT_TRUE(ctrl_a->Start());

  // Invalid peer endpoint.
  EXPECT_THAT(ctrl_a->ExchangePspTokens(self_token, peer_target, Endpoint()),
              StatusIs(kInvalidArgument));

  // Invalid peer target endpoint.
  const Endpoint invalid_peer_target;
  EXPECT_THAT(ctrl_a->ExchangePspTokens(self_token, invalid_peer_target,
                                        host_b.control_plane_listener),
              StatusIs(kInvalidArgument));

  // Invalid SPI (0).
  EXPECT_THAT(
      ctrl_a->ExchangePspTokens(PspToken(Spi(0), Gen(9), {0xbe, 0xef}),
                                peer_target, host_b.control_plane_listener),
      StatusIs(kInvalidArgument));

  // 2. Encryption disabled in server config (SetPspTcpHandler is no-op).
  config_.require_dataplane_encryption = false;
  auto ctrl_disabled = Control::Create(config_, host_b, creds_b_);
  ASSERT_NE(ctrl_disabled, nullptr);
  ctrl_disabled->SetPspTcpHandler(
      [](const PspToken& peer_token, const Endpoint& self_target) {
        return PspToken{Spi(0), Gen(9), {0xbe, 0xef}};
      });
  ASSERT_TRUE(ctrl_disabled->Start());

  auto resp_disabled = ctrl_a->ExchangePspTokens(self_token, peer_target,
                                                 host_b.control_plane_listener);
  EXPECT_FALSE(resp_disabled.ok());
  EXPECT_EQ(resp_disabled.status().code(), kInternal);

  // 3. Encryption enabled but server handler is unconfigured.
  config_.require_dataplane_encryption = true;
  const uint16_t port_c = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(port_c, 0);
  HostInfo host_c = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_c)),
      .data_plane_listeners = {NicInfo::Create("lo/ip/127.0.0.1:20003")},
  };
  auto ctrl_missing = Control::Create(config_, host_c, creds_b_);
  ASSERT_NE(ctrl_missing, nullptr);
  ASSERT_TRUE(ctrl_missing->Start());

  auto resp_missing = ctrl_a->ExchangePspTokens(self_token, peer_target,
                                                host_c.control_plane_listener);
  EXPECT_FALSE(resp_missing.ok());
  EXPECT_EQ(resp_missing.status().code(), kUnimplemented);
}

TEST_F(ControlTest, ConnectRdmaPeer) {
  const uint16_t port_a = util::FindFreePort(AF_INET, /*tcp=*/true);
  const uint16_t port_b = util::FindFreePort(AF_INET, /*tcp=*/true);
  ASSERT_GT(port_a, 0);
  ASSERT_GT(port_b, 0);

  HostInfo host_a = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_a)),
      .data_plane_listeners = {NicInfo::Create("irdma0/rdma/[::1]:1")},
  };
  HostInfo host_b = {
      .control_plane_listener =
          Endpoint::Create(absl::StrCat("127.0.0.1:", port_b)),
      .data_plane_listeners = {NicInfo::Create("irdma0/rdma/[::1]:2")},
  };

  auto ctrl_a = Control::Create(config_, host_a, creds_a_);
  ASSERT_NE(ctrl_a, nullptr);
  ASSERT_TRUE(ctrl_a->Start());

  auto ctrl_b = Control::Create(config_, host_b, creds_b_);
  ASSERT_NE(ctrl_b, nullptr);
  ASSERT_TRUE(ctrl_b->Start());

  // Register an RDMA connect handler on Node B.
  ctrl_b->SetRdmaConnHandler([](const proto::RdmaConnReq& req,
                                proto::RdmaConnResp* resp) -> absl::Status {
    EXPECT_EQ(req.device_name(), "irdma0");
    EXPECT_EQ(req.qpn(), 100);
    EXPECT_EQ(req.psn(), 0x123456);
    EXPECT_EQ(req.rkey(), 0xDEADBEEF);
    resp->set_qpn(200);
    resp->set_gid(req.gid());
    resp->set_psn(0x654321);
    resp->set_rkey(0xCAFEBABE);
    return absl::OkStatus();
  });

  const std::vector<uint8_t> dummy_gid(16, 0xAB);
  auto resp_or = ctrl_a->ConnectRdmaPeer(host_b.control_plane_listener,
                                         "irdma0", 100, dummy_gid, 0x123456,
                                         /*rkey=*/0xDEADBEEF);
  ASSERT_TRUE(resp_or.ok()) << resp_or.status();
  EXPECT_EQ(resp_or->qpn(), 200);
  EXPECT_EQ(resp_or->psn(), 0x654321);
  EXPECT_EQ(resp_or->rkey(), 0xCAFEBABE);
  EXPECT_EQ(resp_or->gid(),
            std::string_view(reinterpret_cast<const char*>(dummy_gid.data()),
                             dummy_gid.size()));

  // Invalid GID size fails fast client-side.
  const std::vector<uint8_t> invalid_gid(10, 0xAB);
  EXPECT_FALSE(ctrl_a
                   ->ConnectRdmaPeer(host_b.control_plane_listener, "irdma0",
                                     100, invalid_gid, 0x123456)
                   .ok());
}

}  // namespace
}  // namespace peregrine::internal::testing
