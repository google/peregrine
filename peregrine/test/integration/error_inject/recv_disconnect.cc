#include "peregrine/test/integration/error_inject/recv_disconnect.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/test/integration/error_inject/error_injector.h"
#include "peregrine/test/integration/error_inject/frame_util.h"

namespace peregrine::integration {

namespace {
uint64_t SocketId(int fd) {
  uint64_t cookie = 0;
  socklen_t len = sizeof(cookie);
  if (::getsockopt(fd, SOL_SOCKET, SO_COOKIE, &cookie, &len) == 0 &&
      cookie != 0) {
    return cookie;
  }
  struct stat st = {};
  if (::fstat(fd, &st) == 0 && st.st_ino != 0) {
    return static_cast<uint64_t>(st.st_ino);
  }
  return 0;
}
}  // namespace

RecvDisconnect::RecvDisconnect(DisconnectMode mode, DisconnectPoint point,
                               uint64_t on_frame, uint64_t every_n_frames)
    : mode_(mode),
      point_(point),
      on_frame_(on_frame),
      every_n_frames_(every_n_frames) {
  CHECK(on_frame_ > 0 || every_n_frames_ > 0);
}

bool RecvDisconnect::shouldInject(uint64_t frame_seq) const {
  if (on_frame_ > 0 && frame_seq == on_frame_) {
    return true;
  }
  return every_n_frames_ > 0 && frame_seq % every_n_frames_ == 0;
}

ssize_t RecvDisconnect::failedRecv() const {
  if (mode_ == DisconnectMode::kRst) {
    errno = ECONNRESET;
    return -1;
  }
  return 0;
}

bool RecvDisconnect::maybeArm(int fd, uint64_t socket_id, const uint8_t* header,
                              size_t delivered) {
  const std::optional<uint32_t> payload_len = ParseDataChunkHeader(header);
  const uint64_t seq =
      payload_len.has_value()
          ? frame_count_.fetch_add(1, std::memory_order_relaxed) + 1
          : 0;
  if (!payload_len.has_value() || !shouldInject(seq)) {
    absl::MutexLock lock(mu_);
    sockets_.erase(fd);
    return false;
  }

  size_t offset = kFrameHeaderSize;
  if (point_ == DisconnectPoint::kMidHeader) {
    offset = kFrameHeaderSize / 2;
  } else if (point_ == DisconnectPoint::kMidPayload) {
    offset = kFrameHeaderSize + *payload_len / 2;
  }
  const size_t bytes_left = offset > delivered ? offset - delivered : 0;
  LOG(WARNING) << "Arming receive-side TCP disconnect on fd=" << fd
               << " at frame #" << seq << " after " << bytes_left << " bytes";
  absl::MutexLock lock(mu_);
  sockets_[fd] = SocketState{
      .socket_id = socket_id, .armed = true, .bytes_left = bytes_left};
  return true;
}

ssize_t RecvDisconnect::OnRecvMsg(int fd, struct msghdr* msg, int flags,
                                  RecvMsgFn real_recvmsg) {
  // Peregrine reads a header or a payload into a single buffer.
  if (msg == nullptr || msg->msg_iov == nullptr || msg->msg_iovlen != 1 ||
      (flags & MSG_PEEK) != 0) {
    return real_recvmsg(fd, msg, flags);
  }

  const uint64_t socket_id = SocketId(fd);
  SocketState state;
  {
    absl::MutexLock lock(mu_);
    if (const auto it = sockets_.find(fd); it != sockets_.end()) {
      if (it->second.socket_id != socket_id) {
        sockets_.erase(it);
      } else {
        state = it->second;
      }
    }
  }
  if (!state.armed) {
    const size_t iov_len = msg->msg_iov[0].iov_len;
    if (state.header_bytes > 0 &&
        iov_len != kFrameHeaderSize - state.header_bytes) {
      state.header_bytes = 0;
      absl::MutexLock lock(mu_);
      sockets_.erase(fd);
    }
    if (state.header_bytes == 0 && iov_len != kFrameHeaderSize) {
      return real_recvmsg(fd, msg, flags);
    }

    const size_t remaining = kFrameHeaderSize - state.header_bytes;
    struct iovec peek_iov = {state.header + state.header_bytes, remaining};
    struct msghdr peek_msg = {};
    peek_msg.msg_iov = &peek_iov;
    peek_msg.msg_iovlen = 1;
    const ssize_t peeked =
        real_recvmsg(fd, &peek_msg, flags | MSG_PEEK | MSG_WAITALL);
    if (peeked == static_cast<ssize_t>(remaining)) {
      if (!maybeArm(fd, socket_id, state.header, state.header_bytes)) {
        return real_recvmsg(fd, msg, flags);
      }
    } else {
      struct iovec read_iov = msg->msg_iov[0];
      if (peeked > 0) {
        read_iov.iov_len =
            std::min(read_iov.iov_len, static_cast<size_t>(peeked));
      }
      struct msghdr read_msg = *msg;
      read_msg.msg_iov = &read_iov;
      const ssize_t received = real_recvmsg(fd, &read_msg, flags);
      msg->msg_flags = read_msg.msg_flags;
      if (received > 0) {
        std::memcpy(state.header + state.header_bytes, read_iov.iov_base,
                    received);
        state.header_bytes += received;
        if (state.header_bytes == kFrameHeaderSize) {
          maybeArm(fd, socket_id, state.header, state.header_bytes);
        } else {
          state.socket_id = socket_id;
          absl::MutexLock lock(mu_);
          sockets_[fd] = state;
        }
      } else if (received == 0 ||
                 (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        const int saved_errno = errno;
        absl::MutexLock lock(mu_);
        sockets_.erase(fd);
        errno = saved_errno;
      }
      return received;
    }
  }

  size_t bytes_left = 0;
  {
    absl::MutexLock lock(mu_);
    const auto it = sockets_.find(fd);
    if (it == sockets_.end() || !it->second.armed) {
      return real_recvmsg(fd, msg, flags);
    }
    SocketState& state = it->second;
    if (state.bytes_left == 0) {
      if (!state.broken) {
        state.broken = true;
        const uint64_t injected =
            injected_count_.fetch_add(1, std::memory_order_relaxed) + 1;
        LOG(WARNING) << "Injecting receive-side TCP disconnect (#" << injected
                     << ") on fd=" << fd;
        BreakConnection(fd, mode_);
      }
      return failedRecv();
    }
    bytes_left = state.bytes_left;
  }

  struct iovec partial_iov = msg->msg_iov[0];
  partial_iov.iov_len = std::min(partial_iov.iov_len, bytes_left);
  struct msghdr partial_msg = *msg;
  partial_msg.msg_iov = &partial_iov;
  const ssize_t received = real_recvmsg(fd, &partial_msg, flags);
  msg->msg_flags = partial_msg.msg_flags;
  if (received > 0) {
    absl::MutexLock lock(mu_);
    if (const auto it = sockets_.find(fd);
        it != sockets_.end() && it->second.armed) {
      it->second.bytes_left -= static_cast<size_t>(received);
    }
  }
  return received;
}

}  // namespace peregrine::integration
