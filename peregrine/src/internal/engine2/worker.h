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
  // Invoked on the worker thread once a channel is unregistered and destroyed
  // (due to I/O error/EOF, `CloseChannel()`, or registration failure). Not
  // invoked during worker destruction.
  using OnChannelClosedFn =
      absl::AnyInvocable<void(const PeerId& peer, ChannelId id)>;

  // Creates and starts a worker for a local rail. When a CPU set is provided,
  // the worker thread pins itself to those CPUs; otherwise it inherits the
  // process affinity. If a close callback is provided, it runs on the worker
  // thread once a channel closes or fails registration. Returns nullptr if
  // creating or registering the event loop or wakeup descriptor fails.
  static std::unique_ptr<Worker> Create(
      int id, int32_t rail_id, std::vector<int> cpu_ids = {},
      OnChannelClosedFn on_channel_closed = nullptr);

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

  // Returns the local rail ID served by this worker.
  int32_t rail_id() const { return rail_id_; }

  // Hands a channel session to the worker's event loop, wakes it, and returns
  // a process-unique handle that can later be passed to `CloseChannel()`.
  // Returns `kInvalidChannelId` if the session is null.
  ChannelId AddChannel(std::unique_ptr<TcpChannelSession> session)
      ABSL_LOCKS_EXCLUDED(inbox_mu_);

  // Asynchronously closes the active channel matching the given handle; once
  // the session is destroyed on the worker thread, the worker's close callback
  // fires with that handle. Unknown or already-closed handles are ignored.
  void CloseChannel(ChannelId id) ABSL_LOCKS_EXCLUDED(inbox_mu_);

  // Signals the worker that a peer has new outgoing work to send.
  void Wake(const PeerId& peer) ABSL_LOCKS_EXCLUDED(inbox_mu_);

 private:
  // Newly handed-off session waiting for registration on the worker thread.
  struct NewSession {
    ChannelId id = kInvalidChannelId;
    std::unique_ptr<TcpChannelSession> session;
  };

  // Per-channel state owned exclusively by the worker thread.
  struct SessionEntry {
    std::unique_ptr<TcpChannelSession> session;
    bool in_tx_ready = false;
    bool in_rx_ready = false;
    bool peer_closed = false;
    bool fatal_error = false;
  };

 private:
  Worker(int id, int32_t rail_id, std::vector<int> cpu_ids,
         OnChannelClosedFn on_channel_closed, fd_t wake_fd,
         std::unique_ptr<Poller> poller);

  // Wakes the event loop immediately.
  void signalWake();

  // Runs the worker's event loop until stopped.
  void run();

  // Processes newly added sessions, pending closes, and woken peers.
  void drainInbox() ABSL_LOCKS_EXCLUDED(inbox_mu_);

  // Adds a channel to the TX/RX runnable queue if not already queued.
  void scheduleTx(ChannelId id, SessionEntry& entry);
  void scheduleRx(ChannelId id, SessionEntry& entry);

  // Drives one fair round of queued RX / TX sessions.
  void driveReadyRx();
  void driveReadyTx();

  // Unregisters and destroys the active session for a channel handle and
  // invokes the worker's close callback.
  void closeSession(ChannelId id);

 private:
  const int id_;
  const int32_t rail_id_;
  const std::vector<int> cpu_ids_;
  OnChannelClosedFn on_channel_closed_;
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
  std::vector<ChannelId> close_ids_ ABSL_GUARDED_BY(inbox_mu_);
  absl::flat_hash_set<PeerId> woken_peers_ ABSL_GUARDED_BY(inbox_mu_);

  // Owned and accessed exclusively on the worker thread (torn down after join).
  absl::flat_hash_map<ChannelId, SessionEntry> sessions_;
  // Reverse index mapping each remote peer to the channels serving it here.
  absl::flat_hash_map<PeerId, std::vector<ChannelId>> peer_channels_;
  std::deque<ChannelId> tx_ready_;
  std::deque<ChannelId> rx_ready_;

  util::Jthread thread_;
};

}  // namespace peregrine::internal::engine2

#endif  // PEREGRINE_SRC_INTERNAL_ENGINE2_WORKER_H_
