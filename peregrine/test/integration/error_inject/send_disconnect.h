#ifndef PEREGRINE_TEST_INTEGRATION_ERROR_INJECT_SEND_DISCONNECT_H_
#define PEREGRINE_TEST_INTEGRATION_ERROR_INJECT_SEND_DISCONNECT_H_

#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>
#include <cstdint>
#include <string_view>

#include "peregrine/test/integration/error_inject/error_injector.h"
#include "peregrine/test/integration/error_inject/frame_util.h"

namespace peregrine::integration {

// Error injector that disconnects a TCP data connection while the sender is in
// the middle of writing a Peregrine data chunk.
class SendDisconnect final : public ErrorInjector {
 public:
  // `on_frame` and `every_n_frames` count the data chunks sent.
  SendDisconnect(DisconnectMode mode, DisconnectPoint point, uint64_t on_frame,
                 uint64_t every_n_frames);

  std::string_view Name() const override { return "send_disconnect"; }

  uint64_t InjectedCount() const override {
    return injected_count_.load(std::memory_order_relaxed);
  }

  ssize_t OnSendMsg(int fd, const struct msghdr* msg, int flags,
                    SendMsgFn real_sendmsg) override;

 private:
  bool shouldInject(uint64_t frame_seq) const;

  const DisconnectMode mode_;
  const DisconnectPoint point_;
  const uint64_t on_frame_;
  const uint64_t every_n_frames_;
  std::atomic<uint64_t> frame_count_{0};
  std::atomic<uint64_t> injected_count_{0};
};

}  // namespace peregrine::integration

#endif  // PEREGRINE_TEST_INTEGRATION_ERROR_INJECT_SEND_DISCONNECT_H_
