// Loopback tests that break a TCP data connection in the middle of a transfer
// and check that the transfer fails cleanly and the transport recovers.

#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <ostream>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/util/util.h"
#include "peregrine/test/integration/datapath-host.h"
#include "peregrine/test/integration/error_inject/error_injector.h"
#include "peregrine/test/integration/error_inject/frame_util.h"
#include "peregrine/test/integration/error_inject/recv_disconnect.h"
#include "peregrine/test/integration/error_inject/send_disconnect.h"
#include "peregrine/test/integration/error_inject/syscall_wrap.h"
#include "peregrine/test/integration/metrics.h"

namespace peregrine::integration {
namespace {

constexpr size_t kBufferBytes = 4 * 1024 * 1024;
constexpr int kConnsPerPeer = 2;
constexpr absl::Duration kTransferDeadline = absl::Seconds(5);

// How one transfer ended.
enum class Outcome {
  kSucceeded,
  kFailed,
  kPostRejected,
  kNeverCompleted,  // No completion callback by the deadline.
};

std::ostream& operator<<(std::ostream& os, Outcome outcome) {
  switch (outcome) {
    case Outcome::kSucceeded:
      return os << "succeeded";
    case Outcome::kFailed:
      return os << "failed";
    case Outcome::kPostRejected:
      return os << "post rejected";
    case Outcome::kNeverCompleted:
      return os << "never completed";
  }
  return os << "unknown";
}

std::string LoopbackEndpoint() {
  return absl::StrCat("127.0.0.1:", util::FindFreePort(AF_INET, /*tcp=*/true));
}

// A sender and a receiver transport in this process, connected over loopback
// TCP, with `injector` (may be null) active for their lifetime.
class Loopback final {
 public:
  explicit Loopback(std::unique_ptr<ErrorInjector> injector)
      : injector_(std::move(injector)) {
    SetActiveErrorInjector(injector_.get());
    const std::string sender_control = LoopbackEndpoint();
    const std::string sender_data = LoopbackEndpoint();
    const std::string receiver_data = LoopbackEndpoint();
    receiver_control_ = LoopbackEndpoint();
    sender_ = std::make_unique<DatapathHost>(
        Component::kSenderDatapath, sender_control, sender_data,
        receiver_control_, receiver_data, kBufferBytes, kConnsPerPeer);
    receiver_ = std::make_unique<DatapathHost>(
        Component::kReceiverDatapath, receiver_control_, receiver_data, "", "",
        kBufferBytes, kConnsPerPeer);
    sender_->GenData();
  }

  ~Loopback() {
    sender_.reset();
    receiver_.reset();
    SetActiveErrorInjector(nullptr);
  }

  // Writes the whole sender buffer to the receiver and waits for its
  // completion callback.
  Outcome Transfer() {
    receiver_->ClearData();
    const Request request = {
        .op = Op::kWrite,
        .laddr = sender_->DataPtr(),
        .raddr = receiver_->DataPtr(),
        .len = kBufferBytes,
    };
    // Shared with the callback, which may run after this call has given up.
    auto completion = std::make_shared<Completion>();
    const absl::StatusOr<Handle> handle =
        sender_->Post(receiver_control_, absl::MakeConstSpan(&request, 1),
                      [completion](Status status) {
                        completion->status = status;
                        completion->done.Notify();
                      });
    if (!handle.ok()) return Outcome::kPostRejected;

    if (!completion->done.WaitForNotificationWithTimeout(kTransferDeadline)) {
      return Outcome::kNeverCompleted;
    }
    return completion->status == Status::kSuccess ? Outcome::kSucceeded
                                                  : Outcome::kFailed;
  }

  bool ReceivedDataMatches() const {
    return sender_->Data() == receiver_->Data();
  }

  uint64_t InjectedCount() const { return injector_->InjectedCount(); }

 private:
  // Result delivered by the completion callback of one transfer.
  struct Completion {
    absl::Notification done;
    Status status = Status::kInProgress;  // Valid once `done` is notified.
  };

  std::unique_ptr<ErrorInjector> injector_;
  std::string receiver_control_;
  std::unique_ptr<DatapathHost> sender_;
  std::unique_ptr<DatapathHost> receiver_;
};

// Disconnects once, halfway through sending the payload of the first data
// chunk.
std::unique_ptr<ErrorInjector> SendFault(DisconnectMode mode) {
  return std::make_unique<SendDisconnect>(mode, DisconnectPoint::kMidPayload,
                                          /*on_frame=*/1,
                                          /*every_n_frames=*/0);
}

// Disconnects once, halfway through receiving the payload of the first data
// chunk.
std::unique_ptr<ErrorInjector> RecvFault(DisconnectMode mode) {
  return std::make_unique<RecvDisconnect>(mode, DisconnectPoint::kMidPayload,
                                          /*on_frame=*/1,
                                          /*every_n_frames=*/0);
}

TEST(LoopbackTest, TransferSucceedsWithoutFault) {
  Loopback loopback(/*injector=*/nullptr);

  EXPECT_EQ(loopback.Transfer(), Outcome::kSucceeded);
  EXPECT_TRUE(loopback.ReceivedDataMatches());
}

TEST(SendFaultTest, EofMidPayloadFailsTransfer) {
  Loopback loopback(SendFault(DisconnectMode::kEof));

  EXPECT_EQ(loopback.Transfer(), Outcome::kFailed);
  EXPECT_EQ(loopback.InjectedCount(), 1);
}

TEST(SendFaultTest, RstMidPayloadFailsTransfer) {
  Loopback loopback(SendFault(DisconnectMode::kRst));

  EXPECT_EQ(loopback.Transfer(), Outcome::kFailed);
  EXPECT_EQ(loopback.InjectedCount(), 1);
}

TEST(RecvFaultTest, EofMidPayloadFailsTransfer) {
  Loopback loopback(RecvFault(DisconnectMode::kEof));

  EXPECT_EQ(loopback.Transfer(), Outcome::kFailed);
  EXPECT_EQ(loopback.InjectedCount(), 1);
}

TEST(RecvFaultTest, RstMidPayloadFailsTransfer) {
  Loopback loopback(RecvFault(DisconnectMode::kRst));

  EXPECT_EQ(loopback.Transfer(), Outcome::kFailed);
  EXPECT_EQ(loopback.InjectedCount(), 1);
}

TEST(RecoveryTest, NextTransferSucceedsAfterSendFault) {
  Loopback loopback(SendFault(DisconnectMode::kEof));

  EXPECT_EQ(loopback.Transfer(), Outcome::kFailed);
  EXPECT_EQ(loopback.Transfer(), Outcome::kSucceeded);
  EXPECT_TRUE(loopback.ReceivedDataMatches());
  EXPECT_EQ(loopback.InjectedCount(), 1);
}

TEST(RecoveryTest, NextTransferSucceedsAfterRecvFault) {
  Loopback loopback(RecvFault(DisconnectMode::kEof));

  EXPECT_EQ(loopback.Transfer(), Outcome::kFailed);
  EXPECT_EQ(loopback.Transfer(), Outcome::kSucceeded);
  EXPECT_TRUE(loopback.ReceivedDataMatches());
  EXPECT_EQ(loopback.InjectedCount(), 1);
}

}  // namespace
}  // namespace peregrine::integration
