#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "grpc/grpc_security_constants.h"
#include "grpcpp/security/credentials.h"
#include "grpcpp/security/server_credentials.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/control/grpc_client.h"
#include "peregrine/src/internal/control/grpc_server.h"
#include "peregrine/src/internal/control/message.pb.h"

namespace peregrine::internal::testing {
namespace {

using ::absl::StatusCode::kPermissionDenied;

constexpr std::string_view kAddr = "127.0.0.1:0";
constexpr std::string_view kAddrPrefix = "127.0.0.1:";
static_assert(kAddr.starts_with(kAddrPrefix));

TEST(GrpcTest, SuccessfulRequest) {
  bool callback_invoked = false;
  auto handler = [&](const proto::ReqMsg& req, proto::RespMsg* resp) {
    callback_invoked = true;
    EXPECT_TRUE(req.has_peer_req());
    return absl::OkStatus();
  };

  const Endpoint self = Endpoint::Create(kAddr);
  auto creds = grpc::InsecureServerCredentials();
  auto server_or = GrpcServer::Create(self, creds, std::move(handler));
  ASSERT_TRUE(server_or.ok()) << server_or.status();
  std::unique_ptr<GrpcServer> server = std::move(*server_or);
  const int port = server->Port();
  ASSERT_GT(port, 0);

  const std::string server_addr = absl::StrCat(kAddrPrefix, port);
  const Endpoint peer = Endpoint::Create(server_addr);
  const GrpcClient client(peer, grpc::InsecureChannelCredentials());

  proto::ReqMsg req;
  req.mutable_peer_req();
  const absl::StatusOr<proto::RespMsg> resp_or = client.SendUnary(req);
  EXPECT_TRUE(resp_or.ok());
  EXPECT_TRUE(callback_invoked);
}

TEST(GrpcTest, FailedRequest) {
  constexpr std::string_view kErrMsg = "Rejected peer control token";
  auto handler = [kErrMsg](const proto::ReqMsg&, proto::RespMsg*) {
    return absl::PermissionDeniedError(kErrMsg);
  };

  const Endpoint self = Endpoint::Create(kAddr);
  auto creds = grpc::InsecureServerCredentials();
  auto server_or = GrpcServer::Create(self, creds, std::move(handler));
  ASSERT_TRUE(server_or.ok()) << server_or.status();
  std::unique_ptr<GrpcServer> server = std::move(*server_or);
  const int port = server->Port();
  ASSERT_GT(port, 0);

  const std::string server_addr = absl::StrCat(kAddrPrefix, port);
  const Endpoint peer = Endpoint::Create(server_addr);
  const GrpcClient client(peer, grpc::InsecureChannelCredentials());

  const proto::ReqMsg req;
  const absl::StatusOr<proto::RespMsg> resp_or = client.SendUnary(req);
  EXPECT_FALSE(resp_or.ok());
  const absl::Status s = resp_or.status();
  EXPECT_EQ(s.code(), kPermissionDenied);
  EXPECT_NE(s.message().find(kErrMsg), std::string::npos);
}

TEST(GrpcTest, NullCredentialsReturnsInvalidArgument) {
  const Endpoint self = Endpoint::Create(kAddr);
  auto valid_handler = [](const proto::ReqMsg&, proto::RespMsg*) {
    return absl::OkStatus();
  };

  auto null_creds_or =
      GrpcServer::Create(self, /*creds=*/nullptr, std::move(valid_handler));
  EXPECT_FALSE(null_creds_or.ok());
  EXPECT_EQ(null_creds_or.status().code(), absl::StatusCode::kInvalidArgument);
}

TEST(GrpcTest, NullHandlerReturnsInvalidArgument) {
  const Endpoint self = Endpoint::Create(kAddr);
  auto valid_creds = grpc::InsecureServerCredentials();

  auto null_handler_or =
      GrpcServer::Create(self, valid_creds, /*handler=*/nullptr);
  EXPECT_FALSE(null_handler_or.ok());
  EXPECT_EQ(null_handler_or.status().code(),
            absl::StatusCode::kInvalidArgument);
}

TEST(GrpcTest, DeadlineExceededWhenServerStalls) {
  absl::Notification release_server;
  auto handler = [&](const proto::ReqMsg&, proto::RespMsg*) {
    release_server.WaitForNotification();
    return absl::OkStatus();
  };

  const Endpoint self = Endpoint::Create(kAddr);
  auto server_or = GrpcServer::Create(
      self, grpc::experimental::LocalServerCredentials(LOCAL_TCP),
      std::move(handler));
  ASSERT_TRUE(server_or.ok()) << server_or.status();
  std::unique_ptr<GrpcServer> server = std::move(*server_or);
  // Declared after `server` so the blocked handler unblocks before shutdown.
  struct ReleaseGuard {
    absl::Notification& n;
    ~ReleaseGuard() {
      if (!n.HasBeenNotified()) n.Notify();
    }
  } release_guard{release_server};

  const Endpoint peer =
      Endpoint::Create(absl::StrCat(kAddrPrefix, server->Port()));
  const GrpcClient client(peer,
                          grpc::experimental::LocalCredentials(LOCAL_TCP));

  const proto::ReqMsg req;
  EXPECT_EQ(client.SendUnary(req, absl::ZeroDuration()).status().code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(client.SendUnary(req, absl::InfiniteDuration()).status().code(),
            absl::StatusCode::kInvalidArgument);

  const absl::StatusOr<proto::RespMsg> resp_or =
      client.SendUnary(req, absl::Milliseconds(100));
  ASSERT_FALSE(resp_or.ok());
  EXPECT_EQ(resp_or.status().code(), absl::StatusCode::kDeadlineExceeded);
}

}  // namespace
}  // namespace peregrine::internal::testing
