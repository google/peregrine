#ifndef PEREGRINE_TEST_INTEGRATION_ERROR_INJECT_RECV_DISCONNECT_H_
#define PEREGRINE_TEST_INTEGRATION_ERROR_INJECT_RECV_DISCONNECT_H_

#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/test/integration/error_inject/error_injector.h"
#include "peregrine/test/integration/error_inject/frame_util.h"

namespace peregrine::integration {

// Error injector that disconnects a TCP data connection while the receiver is
// in the middle of reading a Peregrine data chunk.
class RecvDisconnect final : public ErrorInjector {
 public:
  // `on_frame` and `every_n_frames` count the data chunks received.
  RecvDisconnect(DisconnectMode mode, DisconnectPoint point, uint64_t on_frame,
                 uint64_t every_n_frames);

  std::string_view Name() const override { return "recv_disconnect"; }

  uint64_t InjectedCount() const override {
    return injected_count_.load(std::memory_order_relaxed);
  }

  ssize_t OnSendMsg(int fd, const struct msghdr* msg, int flags,
                    SendMsgFn real_sendmsg) override {
    return real_sendmsg(fd, msg, flags);
  }

  ssize_t OnRecvMsg(int fd, struct msghdr* msg, int flags,
                    RecvMsgFn real_recvmsg) override;

 private:
  // Per-socket partial header tracking and armed cut state.
  struct SocketState {
    uint64_t socket_id = 0;  // Tells the socket apart from a reused fd.
    uint8_t header[kFrameHeaderSize] = {};
    size_t header_bytes = 0;  // Partial header bytes already delivered.
    bool armed = false;
    size_t bytes_left = 0;  // Bytes still delivered before the cut.
    bool broken = false;
  };

  bool shouldInject(uint64_t frame_seq) const;
  // Arms a cut on `fd` if `header` is a data chunk selected for injection.
  bool maybeArm(int fd, uint64_t socket_id, const uint8_t* header,
                size_t delivered);
  ssize_t failedRecv() const;

  const DisconnectMode mode_;
  const DisconnectPoint point_;
  const uint64_t on_frame_;
  const uint64_t every_n_frames_;
  std::atomic<uint64_t> frame_count_{0};
  std::atomic<uint64_t> injected_count_{0};
  absl::Mutex mu_;
  absl::flat_hash_map<int, SocketState> sockets_ ABSL_GUARDED_BY(mu_);
};

}  // namespace peregrine::integration

#endif  // PEREGRINE_TEST_INTEGRATION_ERROR_INJECT_RECV_DISCONNECT_H_
