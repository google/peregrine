#include "peregrine/src/internal/socket/socket_tcp.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <limits>
#include <memory>
#include <string>
#include <string_view>

#include "absl/base/optimization.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/strings/str_cat.h"
#include "peregrine/src/internal/base/constants.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/socket/socket_base.h"
#include "peregrine/src/internal/socket/socket_error.h"
#include "peregrine/src/internal/socket/socket_util.h"
#include "peregrine/src/util/errno.h"

namespace peregrine::internal {

namespace {
using util::Errno;
}  // namespace

std::unique_ptr<TcpSocket> TcpSocket::Create(int family, bool blocking) {
  const fd_t fd = CreateSocket(family, SOCK_STREAM, blocking);
  if ABSL_PREDICT_FALSE (fd.value() < 0) {
    return nullptr;
  }
  constexpr bool kConnected = false;  // will connect later
  auto skt = absl::WrapUnique(new TcpSocket(fd, family, blocking, kConnected));
  if ABSL_PREDICT_FALSE (skt->setNoDelay() < 0 || skt->setUserTimeout() < 0 ||
                         skt->setKeepAlive() < 0) {
    return nullptr;
  }
  LOG(INFO) << okMsg("created", fd);
  return skt;
}

std::unique_ptr<TcpSocket> TcpSocket::Create(fd_t fd, int family,
                                             bool blocking) {
  constexpr bool kConnected = true;  // from an accepted connection
  auto skt = absl::WrapUnique(new TcpSocket(fd, family, blocking, kConnected));
  if ABSL_PREDICT_FALSE (skt->setNoDelay() < 0 || skt->setUserTimeout() < 0 ||
                         skt->setKeepAlive() < 0) {
    return nullptr;
  }
  return skt;
}

TcpSocket::~TcpSocket() {
  DCHECK(invariant());
  if (connected_) Shutdown();
  DCHECK(!connected_);
  LOG(INFO) << okMsg("closing");
  DCHECK(invariant());
  ::close(fd_.value());
  fd_ = fd_t(-1);
}

void TcpSocket::Shutdown() {
  DCHECK(invariant());
  LOG(INFO) << okMsg("shutdown");
  ::shutdown(fd_.value(), SHUT_RDWR);
  connected_ = false;
  DCHECK(invariant());
}

int TcpSocket::setBufSize(const int which, const int size) const {
  DCHECK(invariant());
  DCHECK(which == SO_SNDBUF || which == SO_RCVBUF);
  DCHECK_GE(size, 1);

  if (SetSocketOption(fd_, which, &size, sizeof(size)) < 0) {
    const Errno err(errno);
    const std::string s = which == SO_SNDBUF ? "SO_SNDBUF" : "SO_RCVBUF";
    LOG(WARNING) << errMsg("set " + s, err);
    return -1;
  }
  return 0;
}

int TcpSocket::setNoDelay() const {
  DCHECK(invariant());
  int on = 1;
  if (SetTcpOption(fd_, TCP_NODELAY, &on, sizeof(on)) < 0) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("set TCP_NODELAY", err);
    return -1;
  }
  return 0;
}

int TcpSocket::setUserTimeout() const {
  DCHECK(invariant());
  const unsigned int timeout_ms = kTcpUserTimeoutMs;
  if (SetTcpOption(fd_, TCP_USER_TIMEOUT, &timeout_ms, sizeof(timeout_ms)) <
      0) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("set TCP_USER_TIMEOUT", err);
    return -1;
  }
  return 0;
}

int TcpSocket::setKeepAlive() const {
  DCHECK(invariant());
  const int on = 1;
  if (SetSocketOption(fd_, SO_KEEPALIVE, &on, sizeof(on)) < 0) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("set SO_KEEPALIVE", err);
    return -1;
  }
  const int idle = kTcpKeepIdleSec;
  if (SetTcpOption(fd_, TCP_KEEPIDLE, &idle, sizeof(idle)) < 0) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("set TCP_KEEPIDLE", err);
    return -1;
  }
  const int intvl = kTcpKeepIntvlSec;
  if (SetTcpOption(fd_, TCP_KEEPINTVL, &intvl, sizeof(intvl)) < 0) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("set TCP_KEEPINTVL", err);
    return -1;
  }
  const int cnt = kTcpKeepCnt;
  if (SetTcpOption(fd_, TCP_KEEPCNT, &cnt, sizeof(cnt)) < 0) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("set TCP_KEEPCNT", err);
    return -1;
  }
  return 0;
}

int TcpSocket::Bind(const Endpoint& local) const {
  DCHECK(invariant());

  if (local.HasZeroPort()) {
    int on = 1;
    if ABSL_PREDICT_FALSE (SetIpOption(fd_, IP_BIND_ADDRESS_NO_PORT, &on,
                                       sizeof(on))) {
      const Errno err(errno);
      LOG(WARNING) << errMsg("set IP_BIND_ADDRESS_NO_PORT", err);
      return -1;
    }
  }

  if ABSL_PREDICT_FALSE (SocketBase::Bind(fd_, local) < 0) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("bind", err);
    return -1;
  } else {
    LOG(INFO) << okMsg("bound");
    return 0;
  }
}

int TcpSocket::Listen(const Endpoint& local, int backlog) const {
  DCHECK(invariant());

  int on = 1;
  if ABSL_PREDICT_FALSE (SetSocketOption(fd_, SO_REUSEADDR, &on, sizeof(on))) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("set SO_REUSEADDR", err);
    return -1;
  }
  if ABSL_PREDICT_FALSE (SocketBase::Bind(fd_, local) < 0) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("bind", err);
    return -1;
  } else if (ABSL_PREDICT_FALSE(::listen(fd_.value(), backlog) < 0)) {
    const Errno err(errno);
    LOG(WARNING) << errMsg("listen", err);
    return -1;
  } else {
    LOG(INFO) << okMsg("listening");
    return 0;
  }
}

int TcpSocket::Accept(bool gen_blocking) const {
  DCHECK(invariant());
  DCHECK(IsNonBlocking() || IsBlocking());

  const int flags = (gen_blocking ? 0 : SOCK_NONBLOCK) | SOCK_CLOEXEC;
  while (true) {
    const int ret = ::accept4(fd_.value(), nullptr, nullptr, flags);
    if (ret < 0) {
      const Errno err(errno);
      if (WouldBlock(err)) {
        return kAcceptWouldBlock;
      } else if (Interrupted(err) || err.value() == EPROTO ||
                 err.value() == ECONNABORTED) {
        continue;
      } else if (err.value() == EINVAL) {  // after shutdown()
        LOG(INFO) << okMsg("accept shutdown");
        return kAcceptShutdown;
      } else if (OutOfResource(err)) {
        return kAcceptOutOfResource;
      } else {
        LOG(WARNING) << errMsg("accept", err);
        return kAcceptError;
      }
    } else {
      const fd_t new_fd(ret);
      DCHECK(MatchesBlockingMode(new_fd, gen_blocking));
      LOG(INFO) << okMsg("accepted", new_fd);
      return ret;
    }
  }
}

int TcpSocket::Connect(const Endpoint& peer) {
  DCHECK(invariant());
  DCHECK(!connected_);
  DCHECK(IsNonBlocking() || IsBlocking());

  // Treat EINTR as an error: do not reconnect the same socket.
  if (SocketBase::Connect(fd_, peer) < 0) {
    const Errno err(errno);
    if (InProgress(err)) return kConnectInProgress;
    LOG(WARNING) << errMsg("connect", err);
    return kConnectError;
  } else {
    LOG(INFO) << okMsg("connected");
    connected_ = true;
    return kConnectSuccess;
  }
}

ssize_t TcpSocket::Send(IoVecCursor& iovs) const {
  DCHECK(invariant());
  DCHECK(IsNonBlocking() || IsBlocking());
  DCHECK_LE(iovs.TotalItems(), IOV_MAX);

  const ssize_t all = iovs.RemainingBytes();
  DCHECK_GE(all, 1);
  ssize_t sent = 0;
  struct msghdr msg = {};
  while (true) {
    DCHECK_GE(iovs.RemainingBytes(), 1);
    msg.msg_iov = iovs.Head();
    msg.msg_iovlen = iovs.RemainingItems();
    const ssize_t bytes = ::sendmsg(fd_.value(), &msg, MSG_NOSIGNAL);
    if ABSL_PREDICT_TRUE (bytes > 0) {
      sent += bytes;
      if (iovs.Advance(bytes)) break;
    } else if (bytes < 0) {
      const Errno err(errno);
      if (Interrupted(err)) continue;
      if (WouldBlock(err)) break;
      LOG(WARNING) << errMsg("sendmsg", err);
      return -1;
    } else {  // this won't happen.
      DCHECK_EQ(bytes, 0);
      LOG(WARNING) << ioMsg("sendmsg zero", 0);
      return -1;
    }
  }
  DCHECK((IsBlocking() && sent == all) ||
         (IsNonBlocking() && 0 <= sent && sent <= all));
  return sent;
}

ssize_t TcpSocket::Recv(IoVecCursor& iovs) const {
  DCHECK(invariant());
  DCHECK(IsNonBlocking() || IsBlocking());
  DCHECK_LE(iovs.TotalItems(), IOV_MAX);

  const ssize_t all = iovs.RemainingBytes();
  DCHECK_GE(all, 1);
  ssize_t rcvd = 0;
  struct msghdr msg = {};
  while (true) {
    DCHECK_GE(iovs.RemainingBytes(), 1);
    msg.msg_iov = iovs.Head();
    msg.msg_iovlen = iovs.RemainingItems();
    const ssize_t bytes = ::recvmsg(fd_.value(), &msg, /*flags=*/0);
    if ABSL_PREDICT_TRUE (bytes > 0) {
      rcvd += bytes;
      if (iovs.Advance(bytes)) break;
    } else if (bytes == 0) {  // peer closed connection
      LOG(INFO) << ioMsg("recvmsg eof", 0);
      return rcvd;
    } else {
      const Errno err(errno);
      if (Interrupted(err)) continue;
      if (WouldBlock(err)) break;
      LOG(WARNING) << errMsg("recvmsg", err);
      return -1;
    }
  }
  DCHECK((IsBlocking() && rcvd == all) ||
         (IsNonBlocking() && 0 <= rcvd && rcvd <= all));
  return rcvd;
}

ssize_t TcpSocket::Discard(const size_t len) const {
  DCHECK(invariant());
  DCHECK(IsNonBlocking() || IsBlocking());
  DCHECK_GE(len, 1);
  DCHECK_LE(len, static_cast<size_t>(std::numeric_limits<ssize_t>::max()));

  ssize_t discarded = 0;
  size_t remaining = len;
  while (remaining > 0) {
    // MSG_TRUNC on SOCK_STREAM discards directly in the kernel without copying
    // payload bytes into user space.
    const ssize_t bytes =
        ::recv(fd_.value(), /*buf=*/nullptr, remaining, MSG_TRUNC);
    if ABSL_PREDICT_TRUE (bytes > 0) {
      DCHECK_LE(static_cast<size_t>(bytes), remaining);
      discarded += bytes;
      remaining -= static_cast<size_t>(bytes);
    } else if (bytes == 0) {  // peer closed connection
      LOG(INFO) << ioMsg("recv discard eof", 0);
      return discarded;
    } else {
      const Errno err(errno);
      if (Interrupted(err)) continue;
      if (WouldBlock(err)) break;
      LOG(WARNING) << errMsg("recv discard", err);
      return -1;
    }
  }
  DCHECK((IsBlocking() && discarded == static_cast<ssize_t>(len)) ||
         (IsNonBlocking() && 0 <= discarded &&
          discarded <= static_cast<ssize_t>(len)));
  return discarded;
}

std::string TcpSocket::ToString() const {
  return absl::StrCat("tcp/", SocketBase::ToString());
}

}  // namespace peregrine::internal
