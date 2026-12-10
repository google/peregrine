#include "peregrine/test/integration/error_inject/send_disconnect.h"

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "peregrine/test/integration/error_inject/error_injector.h"
#include "peregrine/test/integration/error_inject/frame_util.h"

namespace peregrine::integration {

SendDisconnect::SendDisconnect(DisconnectMode mode, DisconnectPoint point,
                               uint64_t on_frame, uint64_t every_n_frames)
    : mode_(mode),
      point_(point),
      on_frame_(on_frame),
      every_n_frames_(every_n_frames) {
  CHECK(on_frame_ > 0 || every_n_frames_ > 0);
}

bool SendDisconnect::shouldInject(uint64_t frame_seq) const {
  if (on_frame_ > 0 && frame_seq == on_frame_) {
    return true;
  }
  return every_n_frames_ > 0 && frame_seq % every_n_frames_ == 0;
}

ssize_t SendDisconnect::OnSendMsg(int fd, const struct msghdr* msg, int flags,
                                  SendMsgFn real_sendmsg) {
  // A data chunk is a 64-byte header buffer followed by its payload buffer.
  // Other buffers may precede it in the same call.
  std::optional<size_t> header_index;
  if (msg != nullptr && msg->msg_iov != nullptr) {
    for (size_t i = 0; i + 1 < msg->msg_iovlen; ++i) {
      const struct iovec& header = msg->msg_iov[i];
      if (header.iov_len != kFrameHeaderSize) continue;
      const std::optional<uint32_t> payload_len =
          ParseDataChunkHeader(header.iov_base);
      if (payload_len.has_value() &&
          *payload_len == msg->msg_iov[i + 1].iov_len) {
        header_index = i;
        break;
      }
    }
  }
  if (!header_index.has_value()) {
    return real_sendmsg(fd, msg, flags);
  }

  const uint64_t seq = frame_count_.fetch_add(1, std::memory_order_relaxed) + 1;
  if (!shouldInject(seq)) {
    return real_sendmsg(fd, msg, flags);
  }

  const uint64_t injected =
      injected_count_.fetch_add(1, std::memory_order_relaxed) + 1;
  LOG(WARNING) << "Injecting send-side TCP disconnect (#" << injected
               << ") on fd=" << fd << " at frame #" << seq;

  const struct iovec& header = msg->msg_iov[*header_index];
  const struct iovec& payload = msg->msg_iov[*header_index + 1];
  std::vector<struct iovec> partial_iov(msg->msg_iov,
                                        msg->msg_iov + *header_index);
  switch (point_) {
    case DisconnectPoint::kMidHeader:
      partial_iov.push_back({header.iov_base, kFrameHeaderSize / 2});
      break;
    case DisconnectPoint::kAfterHeader:
      partial_iov.push_back(header);
      break;
    case DisconnectPoint::kMidPayload:
      partial_iov.push_back(header);
      if (payload.iov_len / 2 > 0) {
        partial_iov.push_back({payload.iov_base, payload.iov_len / 2});
      }
      break;
  }
  struct msghdr partial_msg = *msg;
  partial_msg.msg_iov = partial_iov.data();
  partial_msg.msg_iovlen = partial_iov.size();

  real_sendmsg(fd, &partial_msg, flags);
  BreakConnection(fd, mode_);
  errno = (mode_ == DisconnectMode::kRst) ? ECONNRESET : EPIPE;
  return -1;
}

}  // namespace peregrine::integration
