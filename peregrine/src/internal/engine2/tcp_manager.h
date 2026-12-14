#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_TCP_MANAGER_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_TCP_MANAGER_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/engine2/connection_planner.h"
#include "peregrine/src/internal/event/poller.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/socket/socket_tcp.h"
#include "peregrine/src/util/macro.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::internal::engine2 {

// Manages asynchronous TCP listeners and channel establishment.
//
// Thread-safety: This class is thread-safe.
class TcpManager final {
 public:
  // Called with each accepted inbound channel between a local rail and a remote
  // peer rail.
  using OnInboundChannelFn = absl::AnyInvocable<void(
      const PeerId& peer, int32_t local_rail_id, int32_t remote_rail_id,
      std::unique_ptr<Channel> ch)>;

  // Called once per outbound `Connect()` attempt with either the ready channel
  // or the failure status.
  using OnConnectDoneFn =
      absl::AnyInvocable<void(absl::StatusOr<std::unique_ptr<Channel>>) &&>;

  // Creates a TCP manager with per-NIC non-blocking listening sockets and
  // populates the local host's data-plane listeners. The host info and metrics
  // must outlive the manager. Returns nullptr on failure.
  static std::unique_ptr<TcpManager> Create(const Config& config,
                                            HostInfo& self,
                                            EngineMetrics& metrics);

  DISALLOW_COPY(TcpManager);
  DISALLOW_MOVE(TcpManager);

  // Stops the manager and closes all listeners and in-flight channel setups
  // without invoking callbacks.
  ~TcpManager();

  // Registers the inbound channel callback and starts the event loop. Must be
  // called at most once, before `Connect()`.
  void Start(OnInboundChannelFn on_inbound_channel);

  // Stops the manager. Idempotent; also called by `~TcpManager()`.
  void Stop() ABSL_LOCKS_EXCLUDED(mu_);

  // Initiates a non-blocking outbound connection and reports the outcome on
  // the internal poll thread, unless stopped first.
  void Connect(const ConnectionSpec& spec, OnConnectDoneFn on_done)
      ABSL_LOCKS_EXCLUDED(mu_);

 private:
  static constexpr size_t kHelloSize = 24;

  // Non-blocking listening socket, its bound endpoint, and resolved rail ID.
  struct Listener {
    std::unique_ptr<TcpSocket> socket;
    Endpoint endpoint;
    int32_t local_rail_id = kNoRail;
  };

  // Identifies a remote endpoint's peer and rail in the handshake.
  struct PeerRail {
    PeerId peer;
    int32_t rail_id = kNoRail;
    bool operator==(const PeerRail&) const = default;
  };

  // Queued outbound connect request waiting to be started on `poll_thread_`.
  struct PendingConnect {
    ConnectionSpec spec;
    OnConnectDoneFn on_done;
  };

  // One in-flight channel establishment: TCP connect (outbound) + peer hello.
  struct ChannelInit {
    enum class State { kConnecting, kHandshaking };

    State state = State::kHandshaking;
    std::unique_ptr<TcpSocket> socket;
    int32_t local_rail_id = kNoRail;
    std::optional<PeerRail> expected;  // set iff outbound
    OnConnectDoneFn on_done;           // set iff outbound
    absl::Duration expiration;
    std::array<char, kHelloSize> hello = {};
    size_t received = 0;
  };

  TcpManager(const HostInfo& self, EngineMetrics& metrics,
             std::unique_ptr<Poller> poller, fd_t event_fd,
             absl::flat_hash_map<fd_t, Listener> listeners);

  // Returns true iff `Stop()` has been called.
  bool isStopped() const { return stop_.load(std::memory_order_acquire); }

  // Signals `event_fd_` to wake `runLoop()`.
  void wake();

  // Single epoll loop driving accepts, outbound connects, handshakes, and
  // timeouts until `Stop()`.
  void runLoop();

  // Drains `pending_` and starts each queued outbound connect.
  void drainPending() ABSL_LOCKS_EXCLUDED(mu_);

  // Creates a non-blocking socket and initiates an outbound TCP connect.
  void startConnect(PendingConnect req);

  // Sends our hello on a newly connected/accepted socket and registers it on
  // `poller_` to read the peer's hello.
  void beginHandshake(ChannelInit init);

  // Accepts all pending incoming connections on listening socket `fd`.
  bool handleAccept(fd_t fd, uint32_t flag);

  // Advances an in-flight `ChannelInit` (connect completion or hello read).
  bool handleInit(fd_t fd, uint32_t flag);

  // Validates the peer's hello on success and dispatches either the outbound
  // completion callback or the inbound channel callback.
  void finishInit(ChannelInit init, absl::Status status);

  // Records a TCP connect failure metric and invokes the completion callback if
  // set.
  void failConnect(OnConnectDoneFn on_done, absl::Status status);

  // Fails any in-flight `ChannelInit` past its deadline.
  void expireInits();

 private:
  const HostInfo& self_;
  EngineMetrics& metrics_;
  const std::unique_ptr<Poller> poller_;
  const fd_t event_fd_;

  OnInboundChannelFn on_inbound_channel_;

  std::atomic<bool> stop_ = false;
  absl::Mutex mu_;
  bool sealed_ ABSL_GUARDED_BY(mu_) = false;
  std::vector<PendingConnect> pending_ ABSL_GUARDED_BY(mu_);

  // Owned exclusively by `runLoop()` once `Start()` is called.
  absl::flat_hash_map<fd_t, Listener> listeners_;
  absl::flat_hash_map<fd_t, ChannelInit> inits_;

  // Declared last so it is joined before members are destroyed.
  util::Jthread poll_thread_;
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_TCP_MANAGER_H_
