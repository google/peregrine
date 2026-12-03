#include "peregrine/src/internal/socket/socket_util.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <string>
#include <string_view>

#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/time/time.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/socket/socket_error.h"
#include "peregrine/src/internal/util/test_param.h"

namespace peregrine::internal::testing {
namespace {

using ::testing::Combine;
using ::testing::TestParamInfo;
using ::testing::TestWithParam;
using ::testing::Values;

std::string ToString(const TestParamInfo<SocketTestParam>& info) {
  return testing::ToString(info.param);
}

class SocketUtilTest : public TestWithParam<SocketTestParam> {
 protected:
  SocketUtilTest() : cfg_(GetParam()) {}

 protected:
  const SocketTestConfig cfg_;
};

INSTANTIATE_TEST_SUITE_P(, SocketUtilTest,
                         Combine(/*family=*/Values(AF_INET, AF_INET6),
                                 /*blocking=*/Values(true, false)),
                         ToString);

TEST_P(SocketUtilTest, Basic) {
  ASSERT_FALSE(IsValidSocket(fd_t(-1)));
  ASSERT_FALSE(IsValidSocket(fd_t(-2)));

  for (int type : {SOCK_STREAM, SOCK_DGRAM}) {
    const std::string proto = type == SOCK_STREAM ? "tcp" : "udp";
    const fd_t fd = CreateSocket(cfg_.family, type, cfg_.blocking);
    ASSERT_GE(fd.value(), 0);
    ASSERT_TRUE(IsValidSocket(fd));
    ASSERT_EQ(AddrFamily(fd), cfg_.family);
    LOG(INFO) << SuccessMsg(proto, "created", fd);

    if (cfg_.blocking) {
      ASSERT_TRUE(IsBlockingMode(fd));
      ASSERT_FALSE(IsNonBlockingMode(fd));
    } else {
      ASSERT_FALSE(IsBlockingMode(fd));
      ASSERT_TRUE(IsNonBlockingMode(fd));
    }
    ASSERT_TRUE(MatchesBlockingMode(fd, cfg_.blocking));

    int on = 1, off = 0;
    EXPECT_TRUE(!SetSocketOption(fd, SO_REUSEADDR, &on, sizeof(on)));
    EXPECT_TRUE(!SetSocketOption(fd, SO_REUSEADDR, &off, sizeof(off)));

    if (type == SOCK_STREAM) {
      EXPECT_TRUE(!SetTcpOption(fd, TCP_NODELAY, &on, sizeof(on)));
      EXPECT_TRUE(!SetTcpOption(fd, TCP_NODELAY, &off, sizeof(off)));
    }

    EXPECT_TRUE(!SetIpOption(fd, IP_BIND_ADDRESS_NO_PORT, &on, sizeof(on)));
    EXPECT_TRUE(!SetIpOption(fd, IP_BIND_ADDRESS_NO_PORT, &off, sizeof(off)));

    for (bool send : {true, false}) {
      EXPECT_EQ(GetTimeout(fd, send), absl::ZeroDuration());
      EXPECT_EQ(SetTimeout(fd, send, absl::Seconds(1)), 0);
      EXPECT_EQ(GetTimeout(fd, send), absl::Seconds(1));
      EXPECT_EQ(SetTimeout(fd, send, absl::ZeroDuration()), 0);
      EXPECT_EQ(GetTimeout(fd, send), absl::ZeroDuration());
    }

    int err = -3;
    socklen_t len = sizeof(err);
    EXPECT_TRUE(!GetSocketOption(fd, SO_ERROR, &err, &len));
    EXPECT_EQ(err, 0);
    EXPECT_EQ(GetSocketError(fd), 0);

    if (cfg_.family == AF_INET) {
      EXPECT_EQ(SelfAddrPort(fd), "0.0.0.0:0");
    } else {
      EXPECT_EQ(SelfAddrPort(fd), "[::]:0");
    }
    EXPECT_EQ(PeerAddrPort(fd), "*");  // not connected

    LOG(INFO) << "ip:port pair = " << AddrPortPair(fd);
    LOG(INFO) << SuccessMsg(proto, "close", fd);

    ASSERT_TRUE(IsValidSocket(fd));
    ASSERT_EQ(::close(fd.value()), 0);
  }
}

TEST(SocketUtilBasicTest, ToIPv4AddrPortString) {
  struct sockaddr_storage ss = {};
  struct sockaddr_in* sa_in = (struct sockaddr_in*)&ss;
  sa_in->sin_family = AF_INET;
  sa_in->sin_port = htons(23456);
  ASSERT_EQ(inet_pton(AF_INET, "127.0.0.1", &sa_in->sin_addr), 1);
  EXPECT_EQ(ToIpAddrPortString(ss), "127.0.0.1:23456");
}

TEST(SocketUtilBasicTest, ToIPv6AddrPortString) {
  struct sockaddr_storage ss = {};
  struct sockaddr_in6* sa_in6 = (struct sockaddr_in6*)&ss;
  sa_in6->sin6_family = AF_INET6;
  sa_in6->sin6_port = htons(34567);
  ASSERT_EQ(inet_pton(AF_INET6, "::1", &sa_in6->sin6_addr), 1);
  EXPECT_EQ(ToIpAddrPortString(ss), "[::1]:34567");
}

}  // namespace
}  // namespace peregrine::internal::testing
