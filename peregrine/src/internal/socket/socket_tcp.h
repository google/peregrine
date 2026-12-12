#ifndef PEREGRINE_SRC_INTERNAL_SOCKET_SOCKET_TCP_H_
#define PEREGRINE_SRC_INTERNAL_SOCKET_SOCKET_TCP_H_

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>

#include <cstddef>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>

#include "absl/log/check.h"
#include "peregrine/src/internal/base/constants.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/socket/socket_base.h"
#include "peregrine/src/internal/socket/socket_util.h"
#include "peregrine/src/util/errno.h"

namespace peregrine::internal {

// This class wraps a TCP/IPv{4,6} socket for reliable network communications.
// This class is thread-compatible but not thread-safe.
class TcpSocket final : public SocketBase {
 public:
  // Creates an unconnected tcp socket.
  static std::unique_ptr<TcpSocket> Create(int family, bool blocking);

  // Creates a connected tcp socket.
  static std::unique_ptr<TcpSocket> Create(fd_t fd, int family, bool blocking);

  // Destructor closes the socket.
  ~TcpSocket();

  // Shuts down the socket for both send and recv.
  void Shutdown();

  // Binds to the `local` endpoint. Returns 0 on success, -1 on error.
  int Bind(const Endpoint& local) const;

  // Listens on the `local` endpoint. Returns 0 on success, -1 on error.
  int Listen(const Endpoint& local, int backlog = kTcpListenBacklog) const;

  // Accepts a new connection to this listening socket, using `gen_blocking`
  // to set the blocking/non-blocking mode of the newly spawned socket.
  // Returns the new socket file descriptor (>= 0) on success.
  // On failure, returns a negative value:
  //   -2  if no pending connection is available
  //   -10 if the listening socket has been shut down
  //   -11 if out of resources
  //   -1  on any other error.
  int Accept(bool gen_blocking) const;

  // Connects to the `peer` endpoint. Returns 0 if the connection is
  // established, 1 if the connection is in progress, and -1 on error.
  int Connect(const Endpoint& peer);

  // Sends the data remaining in `iovs`, advancing it by the bytes sent.
  // Returns the number of sent bytes (>= 0) on success, or -1 on error.
  // In all cases, `iovs` reflects how far the send has gone, so the next
  // `Send()` can continue from where the previous call left off.
  ssize_t Send(IoVecCursor& iovs) const;

  // Receives data into the remaining `iovs`, advancing it by the bytes read.
  // Returns the number of received bytes (>= 0) on success, or -1 on error.
  // In all cases, `iovs` reflects how far the receive has gone, so the next
  // `Recv()` can continue from where the previous call left off.
  ssize_t Recv(IoVecCursor& iovs) const;

  // Discards `len` bytes (blocking) or up to `len` bytes (non-blocking) from
  // the socket without copying payload data into user space.
  // Returns the number of discarded bytes (>= 0) on success (0 on EOF or
  // EAGAIN), or -1 on error.
  ssize_t Discard(size_t len) const;

  // Returns a self/peer address pair string of the socket.
  std::string ToString() const;

 private:
  // Constructor with a valid file descriptor `fd`.
  // The `fd` comes from a successful `Create()` or `Accept()` call.
  TcpSocket(fd_t fd, int family, bool blocking, bool connected)
      : SocketBase(fd, family, blocking, connected) {
    DCHECK(invariant());
  }

  // Sets the send/recv buffer size to `size`.
  // Returns 0 on success, -1 on error.
  int setBufSize(int which, int size) const;

  // Sets TCP_NODELAY to disable Nagle's algorithm.
  // Returns 0 on success, -1 on error.
  int setNoDelay() const;

  // Sets TCP_USER_TIMEOUT to bound unacknowledged transmit stalls.
  // Returns 0 on success, -1 on error.
  int setUserTimeout() const;

  // Enables SO_KEEPALIVE and configures probe timing for idle or receive-only
  // connections. Returns 0 on success, -1 on error.
  int setKeepAlive() const;

 private:
  // Returns a success message for the last socket operation.
  static std::string okMsg(std::string_view func, fd_t fd) {
    return SuccessMsg(kTcp, func, fd);
  }

  // Returns a success message for the last socket operation.
  std::string okMsg(std::string_view func) const {
    return SuccessMsg(kTcp, func, fd_);
  }

  // Returns a success message for the socket send/recv call.
  std::string ioMsg(std::string_view func, size_t bytes) const {
    return SuccessMsg(kTcp, func, fd_, bytes);
  }

  // Returns an error message for the last socket operation.
  std::string errMsg(std::string_view func, util::Errno err) const {
    return ErrorMsg(kTcp, func, fd_, err);
  }

  static constexpr std::string_view kTcp = "tcp";
};

static_assert(sizeof(TcpSocket) == 8);

inline std::ostream& operator<<(std::ostream& os, const TcpSocket& s) {
  return os << s.ToString();
}

}  // namespace peregrine::internal

#endif  // PEREGRINE_SRC_INTERNAL_SOCKET_SOCKET_TCP_H_
