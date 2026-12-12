#include "peregrine/src/internal/socket/socket_tcp.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/constants.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/socket/socket_test_util.h"
#include "peregrine/src/internal/util/test_param.h"
#include "peregrine/src/internal/util/test_util.h"
#include "peregrine/src/util/thread.h"
#include "peregrine/src/util/util.h"

namespace peregrine::internal::testing {
namespace {

using ::testing::Combine;
using ::testing::Eq;
using ::testing::Ne;
using ::testing::Pointwise;
using ::testing::TestParamInfo;
using ::testing::TestWithParam;
using ::testing::Values;

std::string ToString(const TestParamInfo<SocketTestParam>& info) {
  return testing::ToString(info.param);
}

// Connection establishment is always blocking to make the code simpler.
// After that, socket blocking mode is set according to `cfg_.blocking`.
class TcpSocketTest : public TestWithParam<SocketTestParam> {
 protected:
  TcpSocketTest()
      : cfg_(GetParam()),
        local_(IpLocalhost(cfg_.family), TestOnly_FindFreeTcpPort(cfg_.family)),
        listener_(TestOnly_CreateTcpSocket(cfg_.family, /*blocking=*/true)),
        connector_(TestOnly_CreateTcpSocket(cfg_.family, /*blocking=*/true)) {
    DCHECK(listener_->IsValid());
    DCHECK(connector_->IsValid());
    DCHECK(!listener_->IsConnected());
    DCHECK(!connector_->IsConnected());
    DCHECK_NE(listener_->fd(), connector_->fd());
  }

 protected:
  const SocketTestConfig cfg_;
  const Endpoint local_;
  const std::unique_ptr<TcpSocket> listener_;
  const std::unique_ptr<TcpSocket> connector_;
};

INSTANTIATE_TEST_SUITE_P(, TcpSocketTest,
                         Combine(/*family=*/Values(AF_INET, AF_INET6),
                                 /*blocking=*/Values(true, false)),
                         ToString);

TEST_P(TcpSocketTest, ScatterGather) {
  // Create some data to send and a buffer to receive it.
  constexpr ssize_t kDataSize = 16UL << 20;
  std::vector<Byte> send_buf(kDataSize);
  std::vector<Byte> recv_buf(kDataSize, 0x00);
  util::RandomNonZero(absl::MakeSpan(send_buf));
  ASSERT_THAT(recv_buf, Pointwise(Ne(), send_buf));

  // First, create a server thread.
  absl::Notification server_ready;
  util::Thread server([&]() {
    CHECK(!listener_->Listen(local_));
    server_ready.Notify();
    DCHECK(listener_->IsBlocking());
    const int ret = listener_->Accept(cfg_.blocking);
    CHECK_GE(ret, 0);

    const fd_t new_fd(ret);
    auto new_socket = TcpSocket::Create(new_fd, cfg_.family, cfg_.blocking);
    DCHECK(new_socket->IsConnected());
    DCHECK(new_socket->MatchesBlocking());
    auto iovs = CreateIoVecCursor(recv_buf, /*splits=*/2);
    if (cfg_.blocking) {
      CHECK(new_socket->IsBlocking());
      CHECK_EQ(new_socket->Recv(*iovs), kDataSize);
    } else {
      CHECK(new_socket->IsNonBlocking());
      ssize_t rcvd = 0;
      while (true) {
        const ssize_t bytes = new_socket->Recv(*iovs);
        if (bytes < 0) break;
        if (rcvd += bytes; rcvd >= kDataSize) break;
        if (bytes == 0) absl::SleepFor(absl::Milliseconds(10));
      }
      CHECK_EQ(rcvd, kDataSize);
    }
  });

  // Second, create a client thread.
  util::Thread client([&]() {
    server_ready.WaitForNotification();
    const Endpoint local_ip(local_.GetIpAddr(), 0);
    CHECK(!connector_->Bind(local_ip));
    CHECK(!connector_->Connect(local_));
    DCHECK(connector_->IsConnected());
    auto iovs = CreateIoVecCursor(send_buf, /*splits=*/3);
    if (cfg_.blocking) {
      CHECK(connector_->IsBlocking());
      CHECK_EQ(connector_->Send(*iovs), kDataSize);
    } else {
      CHECK(!connector_->SetBlocking(false));
      CHECK(connector_->IsNonBlocking());
      ssize_t sent = 0;
      while (true) {
        const ssize_t bytes = connector_->Send(*iovs);
        if (bytes < 0) break;
        if (sent += bytes; sent >= kDataSize) break;
        if (bytes == 0) absl::SleepFor(absl::Milliseconds(10));
      }
      CHECK_EQ(sent, kDataSize);
    }
  });

  // Wait for both threads to finish.
  client.join();
  server.join();

  // Check that the recv buffer matches the send buffer.
  EXPECT_THAT(recv_buf, Pointwise(Eq(), send_buf));
}

TEST_P(TcpSocketTest, Discard) {
  constexpr size_t kDiscardSize = 512UL << 10;
  constexpr size_t kTailSize = 4UL << 10;
  std::vector<Byte> send_buf(kDiscardSize + kTailSize);
  std::vector<Byte> tail_buf(kTailSize, 0x00);
  util::RandomNonZero(absl::MakeSpan(send_buf));

  absl::Notification server_ready;
  absl::Notification client_done;
  util::Thread server([&]() {
    CHECK(!listener_->Listen(local_));
    server_ready.Notify();
    const int ret = listener_->Accept(cfg_.blocking);
    CHECK_GE(ret, 0);

    auto new_socket = TcpSocket::Create(fd_t(ret), cfg_.family, cfg_.blocking);
    size_t remaining = kDiscardSize;
    while (remaining > 0) {
      const ssize_t n = new_socket->Discard(remaining);
      CHECK_GE(n, 0);
      remaining -= static_cast<size_t>(n);
      if (n == 0) absl::SleepFor(absl::Milliseconds(1));
    }

    auto iovs = CreateIoVecCursor(tail_buf, /*splits=*/1);
    while (iovs->RemainingBytes() > 0) {
      const ssize_t n = new_socket->Recv(*iovs);
      CHECK_GE(n, 0);
      if (n == 0) absl::SleepFor(absl::Milliseconds(1));
    }

    client_done.WaitForNotification();
    CHECK_EQ(new_socket->Discard(64), 0);
  });

  util::Thread client([&]() {
    server_ready.WaitForNotification();
    const Endpoint local_ip(local_.GetIpAddr(), 0);
    CHECK(!connector_->Bind(local_ip));
    CHECK(!connector_->Connect(local_));
    auto iovs = CreateIoVecCursor(send_buf, /*splits=*/2);
    CHECK_EQ(connector_->Send(*iovs), static_cast<ssize_t>(send_buf.size()));
    connector_->Shutdown();
    client_done.Notify();
  });

  client.join();
  server.join();

  const std::vector<Byte> expected_tail(send_buf.begin() + kDiscardSize,
                                        send_buf.end());
  EXPECT_THAT(tail_buf, Pointwise(Eq(), expected_tail));
}

TEST_P(TcpSocketTest, TcpNoDelay) {
  int opt = 0;
  socklen_t len = sizeof(opt);
  ASSERT_EQ(::getsockopt(listener_->fd().value(), IPPROTO_TCP, TCP_NODELAY,
                         &opt, &len),
            0);
  EXPECT_NE(opt, 0);

  ASSERT_EQ(::getsockopt(connector_->fd().value(), IPPROTO_TCP, TCP_NODELAY,
                         &opt, &len),
            0);
  EXPECT_NE(opt, 0);
}

TEST_P(TcpSocketTest, TcpUserTimeout) {
  ASSERT_EQ(listener_->Listen(local_), 0);
  ASSERT_EQ(connector_->Connect(local_), 0);
  const int accepted_fd = listener_->Accept(cfg_.blocking);
  ASSERT_GE(accepted_fd, 0);
  std::unique_ptr<TcpSocket> accepted =
      TcpSocket::Create(fd_t(accepted_fd), cfg_.family, cfg_.blocking);
  ASSERT_NE(accepted, nullptr);

  for (const TcpSocket* sock :
       {listener_.get(), connector_.get(), accepted.get()}) {
    unsigned int timeout_ms = 0;
    socklen_t len = sizeof(timeout_ms);
    ASSERT_EQ(::getsockopt(sock->fd().value(), IPPROTO_TCP, TCP_USER_TIMEOUT,
                           &timeout_ms, &len),
              0);
    EXPECT_EQ(timeout_ms, kTcpUserTimeoutMs);
  }
}

TEST_P(TcpSocketTest, TcpKeepAlive) {
  ASSERT_EQ(listener_->Listen(local_), 0);
  ASSERT_EQ(connector_->Connect(local_), 0);
  const int accepted_fd = listener_->Accept(cfg_.blocking);
  ASSERT_GE(accepted_fd, 0);
  std::unique_ptr<TcpSocket> accepted =
      TcpSocket::Create(fd_t(accepted_fd), cfg_.family, cfg_.blocking);
  ASSERT_NE(accepted, nullptr);

  for (const TcpSocket* sock :
       {listener_.get(), connector_.get(), accepted.get()}) {
    int opt = 0;
    socklen_t len = sizeof(opt);
    ASSERT_EQ(::getsockopt(sock->fd().value(), SOL_SOCKET, SO_KEEPALIVE, &opt,
                           &len),
              0);
    EXPECT_NE(opt, 0);

    opt = 0;
    len = sizeof(opt);
    ASSERT_EQ(::getsockopt(sock->fd().value(), IPPROTO_TCP, TCP_KEEPIDLE, &opt,
                           &len),
              0);
    EXPECT_EQ(opt, kTcpKeepIdleSec);

    opt = 0;
    len = sizeof(opt);
    ASSERT_EQ(::getsockopt(sock->fd().value(), IPPROTO_TCP, TCP_KEEPINTVL, &opt,
                           &len),
              0);
    EXPECT_EQ(opt, kTcpKeepIntvlSec);

    opt = 0;
    len = sizeof(opt);
    ASSERT_EQ(::getsockopt(sock->fd().value(), IPPROTO_TCP, TCP_KEEPCNT, &opt,
                           &len),
              0);
    EXPECT_EQ(opt, kTcpKeepCnt);
  }
}

}  // namespace
}  // namespace peregrine::internal::testing
