#ifndef PEREGRINE_SRC_INTERNAL_ENGINE2_WORKER_H_
#define PEREGRINE_SRC_INTERNAL_ENGINE2_WORKER_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/engine2/tcp_channel_session.h"
#include "peregrine/src/internal/event/poller.h"
#include "peregrine/src/util/macro.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::internal::engine2 {

// Drives non-blocking I/O over assigned channel sessions for one local rail on
// a dedicated epoll thread.
//
// Thread-safety: This class is thread-safe.
class Worker final {
 public:
  // Invoked once on the worker thread after a channel session is destroyed on
  // close or registration failure. Not invoked during worker destruction.
  using OnChannelClosedFn = absl::AnyInvocable<void() &&>;

  // Creates and starts a worker for a local rail. When `cpu_ids` is non-empty,
  // the worker thread pins itself to that CPU affinity mask; otherwise it stays
  // unpinned and inherits the process affinity.
  Worker(int id, int32_t rail_id, std::vector<int> cpu_ids = {});

  DISALLOW_COPY(Worker);
  DISALLOW_MOVE(Worker);

  // Stops the worker thread and destroys all assigned sessions without invoking
  // their close callbacks.
  ~Worker();

  // Stops and joins the worker thread without destroying the worker object.
  // Idempotent, but must not be called concurrently with itself or `~Worker()`.
  // Callers owning multiple workers that may signal each other must stop all
  // workers before destroying any of them.
  void Stop() ABSL_LOCKS_EXCLUDED(inbox_mu_);

  // Returns the worker's numeric identifier.
  int id() const { return id_; }

  // Hands a channel session to the worker's event loop and wakes it. If
  // provided, the close callback runs once when the channel closes or fails
  // registration.
  void AddChannel(std::unique_ptr<TcpChannelSession> session,
                  OnChannelClosedFn on_closed = nullptr)
      ABSL_LOCKS_EXCLUDED(inbox_mu_);

  // Signals the worker that a peer has new outgoing work to send.
  void Wake(const PeerId& peer) ABSL_LOCKS_EXCLUDED(inbox_mu_);

 private:
  // Newly handed-off channel session waiting to be registered on the worker
  // thread.
  struct NewSession {
    std::unique_ptr<TcpChannelSession> session;
    OnChannelClosedFn on_closed;
  };

  // Per-channel state owned exclusively by the worker thread.
  struct SessionEntry {
    std::unique_ptr<TcpChannelSession> session;
    OnChannelClosedFn on_closed;
    bool in_tx_ready = false;
    bool in_rx_ready = false;
    bool peer_closed = false;
    bool fatal_error = false;
  };

 private:
  // Wakes the event loop immediately.
  void signalWake();

  // Runs the worker's event loop until stopped.
  void run();

  // Registers newly handed-off sessions and schedules TX for woken peers.
  void drainInbox() ABSL_LOCKS_EXCLUDED(inbox_mu_);

  // Adds a file descriptor to the TX/RX runnable queue if not already queued.
  void scheduleTx(fd_t fd, SessionEntry& entry);
  void scheduleRx(fd_t fd, SessionEntry& entry);

  // Drives one fair round of queued RX / TX sessions.
  void driveReadyRx();
  void driveReadyTx();

  // Unregisters and destroys the session for a file descriptor and invokes its
  // close callback if set.
  void closeSession(fd_t fd);

 private:
  const int id_;
  const int32_t rail_id_;
  const std::vector<int> cpu_ids_;
  const fd_t wake_fd_;

  // Owned event loop and cross-thread wakeup state.
  std::unique_ptr<Poller> poller_;
  std::atomic<bool> stop_{false};
  // Fast-path flag so the busy loop skips locking when the inbox is empty.
  std::atomic<bool> has_inbox_work_{false};

  // Cross-thread inbox and sleep state. Wakeups only write to the eventfd when
  // transitioning out of the sleeping state.
  absl::Mutex inbox_mu_;
  bool sleeping_ ABSL_GUARDED_BY(inbox_mu_) = false;
  std::vector<NewSession> new_sessions_ ABSL_GUARDED_BY(inbox_mu_);
  absl::flat_hash_set<PeerId> woken_peers_ ABSL_GUARDED_BY(inbox_mu_);

  // Owned and accessed exclusively on the worker thread (torn down after join).
  absl::flat_hash_map<fd_t, SessionEntry> sessions_;
  // Reverse index mapping each remote peer to the fds serving it here.
  absl::flat_hash_map<PeerId, std::vector<fd_t>> peer_fds_;
  std::deque<fd_t> tx_ready_;
  std::deque<fd_t> rx_ready_;

  util::Jthread thread_;
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_WORKER_H_
