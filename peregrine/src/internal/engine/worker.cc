#include "peregrine/src/internal/engine/worker.h"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/engine/assumptions.h"
#include "peregrine/src/internal/engine/tcp_channel_session.h"
#include "peregrine/src/internal/event/poller.h"
#include "peregrine/src/internal/lib/numa.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::internal {
namespace {

constexpr int kMaxEvents = 64;
constexpr uint32_t kChannelEvents = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;

// Allocates a process-unique non-zero handle for each registered channel.
ChannelId NextChannelId() {
  static std::atomic<ChannelId::ValueType> next_id{1};
  return ChannelId(next_id.fetch_add(1, std::memory_order_relaxed));
}

}  // namespace

std::unique_ptr<Worker> Worker::Create(const int id, const int32_t rail_id,
                                       std::vector<int> cpu_ids,
                                       OnChannelClosedFn on_channel_closed) {
  std::unique_ptr<Poller> poller = Poller::Create();
  if (ABSL_PREDICT_FALSE(poller == nullptr)) {
    LOG(ERROR) << "worker #" << id << " failed to create poller";
    return nullptr;
  }
  const int raw_wake_fd = ::eventfd(/*initval=*/0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (ABSL_PREDICT_FALSE(raw_wake_fd < 0)) {
    LOG(ERROR) << "worker #" << id
               << " failed to create eventfd: errno=" << errno;
    return nullptr;
  }
  const fd_t wake_fd(raw_wake_fd);
  if (ABSL_PREDICT_FALSE(
          poller->Register(wake_fd, EPOLLIN, kInvalidChannelId.value()) < 0)) {
    LOG(ERROR) << "worker #" << id << " failed to register wake_fd";
    ::close(raw_wake_fd);
    return nullptr;
  }
  return absl::WrapUnique(new Worker(id, rail_id, std::move(cpu_ids),
                                     std::move(on_channel_closed), wake_fd,
                                     std::move(poller)));
}

Worker::Worker(const int id, const int32_t rail_id, std::vector<int> cpu_ids,
               OnChannelClosedFn on_channel_closed, const fd_t wake_fd,
               std::unique_ptr<Poller> poller)
    : id_(id),
      rail_id_(rail_id),
      cpu_ids_(std::move(cpu_ids)),
      on_channel_closed_(std::move(on_channel_closed)),
      wake_fd_(wake_fd),
      poller_(std::move(poller)),
      thread_([this] { run(); }) {}

Worker::~Worker() {
  Stop();
  sessions_.clear();
  peer_channels_.clear();
  if (wake_fd_.value() >= 0) ::close(wake_fd_.value());
}

void Worker::Stop() {
  {
    absl::MutexLock lock(inbox_mu_);
    stop_.store(true, std::memory_order_release);
    sleeping_ = false;
  }
  if (thread_.joinable()) {
    signalWake();
    thread_.join();
  }
}

ChannelId Worker::AddChannel(std::unique_ptr<TcpChannelSession> session) {
  if (ABSL_PREDICT_FALSE(session == nullptr)) {
    return kInvalidChannelId;
  }
  const ChannelId id = NextChannelId();
  bool should_signal = false;
  {
    absl::MutexLock lock(inbox_mu_);
    new_sessions_.push_back(NewSession{
        .id = id,
        .session = std::move(session),
    });
    has_inbox_work_.store(true, std::memory_order_release);
    should_signal = std::exchange(sleeping_, false);
  }
  if (should_signal) signalWake();
  return id;
}

void Worker::CloseChannel(const ChannelId id) {
  if (ABSL_PREDICT_FALSE(id == kInvalidChannelId)) return;
  bool should_signal = false;
  {
    absl::MutexLock lock(inbox_mu_);
    close_ids_.push_back(id);
    has_inbox_work_.store(true, std::memory_order_release);
    should_signal = std::exchange(sleeping_, false);
  }
  if (should_signal) signalWake();
}

void Worker::Wake(const PeerId& peer) {
  bool should_signal = false;
  {
    absl::MutexLock lock(inbox_mu_);
    woken_peers_.insert(peer);
    has_inbox_work_.store(true, std::memory_order_release);
    should_signal = std::exchange(sleeping_, false);
  }
  if (should_signal) signalWake();
}

void Worker::signalWake() {
  const uint64_t one = 1;
  while (ABSL_PREDICT_FALSE(::write(wake_fd_.value(), &one, sizeof(one)) < 0)) {
    if (errno == EINTR) continue;
    if (errno != EAGAIN) {
      LOG_EVERY_N_SEC(WARNING, 1)
          << "worker #" << id_ << " wake_fd write failed: errno=" << errno;
    }
    break;
  }
}

void Worker::run() {
  if (!cpu_ids_.empty()) {
    if (const absl::Status status = PinCurrentThreadToCpuSet(cpu_ids_);
        !status.ok()) {
      LOG(WARNING) << "worker #" << id_ << " rail " << rail_id_
                   << " failed to pin to " << cpu_ids_.size()
                   << " cpus: " << status;
    }
  }

  std::array<epoll_event, kMaxEvents> events = {};

  while (!stop_.load(std::memory_order_acquire)) {
    // 1. Wait for events; sleep only if local queues and inbox are empty.
    int timeout_ms = 0;
    if (rx_ready_.empty() && tx_ready_.empty()) {
      absl::MutexLock lock(inbox_mu_);
      if (!stop_.load(std::memory_order_relaxed) && new_sessions_.empty() &&
          close_ids_.empty() && woken_peers_.empty()) {
        sleeping_ = true;
        timeout_ms = -1;
      }
    }
    const int n = poller_->BlockingWait(events.data(), kMaxEvents, timeout_ms);
    if (stop_.load(std::memory_order_acquire)) return;

    // 2. Enqueue channels that epoll reported as readable or writable.
    for (int i = 0; i < n; ++i) {
      const ChannelId id(events[i].data.u64);
      const uint32_t flags = events[i].events;

      if (id == kInvalidChannelId) {
        // One read resets the eventfd counter so epoll does not keep firing.
        uint64_t val = 0;
        if (ABSL_PREDICT_FALSE(::read(wake_fd_.value(), &val, sizeof(val)) <
                                   0 &&
                               errno != EAGAIN && errno != EINTR)) {
          LOG_EVERY_N_SEC(WARNING, 1)
              << "worker #" << id_ << " wake_fd read failed: errno=" << errno;
        }
        continue;
      }

      const auto it = sessions_.find(id);
      if (it == sessions_.end()) continue;
      SessionEntry& entry = it->second;

      const bool readable = (flags & EPOLLIN) != 0;
      const bool became_writable = (flags & EPOLLOUT) != 0;
      const bool peer_closed = (flags & (EPOLLRDHUP | EPOLLHUP)) != 0;
      const bool fatal_error = (flags & (EPOLLERR | EPOLLHUP)) != 0;

      if (peer_closed) entry.peer_closed = true;
      if (fatal_error) entry.fatal_error = true;

      // Drain buffered RX (e.g., final ACKs/data) before closing on peer close.
      if (readable || peer_closed || entry.in_rx_ready) {
        scheduleRx(id, entry);
      } else if (fatal_error) {
        closeSession(id);
        continue;
      }

      // Socket send buffer has room again; resume paused TX.
      if (became_writable) {
        entry.session->ClearTxBlocked();
        scheduleTx(id, entry);
      }
    }

    // 3. Clear sleep state and drain newly added sessions and woken peers.
    if (timeout_ms < 0 || has_inbox_work_.load(std::memory_order_acquire)) {
      drainInbox();
    }

    // 4. Run one bounded round of reads, then writes, across queued sockets.
    driveReadyRx();
    driveReadyTx();
  }
}

void Worker::drainInbox() {
  static_assert(assumptions::kLocalIdentityIsReadOnlyAfterControlPlaneStarts);

  // 1. Swap inbox out under lock so epoll registration and lookups don't block
  //    callers posting wakes, new sessions, or closes.
  std::vector<NewSession> new_sessions;
  std::vector<ChannelId> close_ids;
  absl::flat_hash_set<PeerId> woken_peers;
  {
    absl::MutexLock lock(inbox_mu_);
    sleeping_ = false;
    new_sessions.swap(new_sessions_);
    close_ids.swap(close_ids_);
    woken_peers.swap(woken_peers_);
    has_inbox_work_.store(false, std::memory_order_relaxed);
  }

  // 2. Register newly handed-off sessions before applying closes, since a
  //    channel's unique ID is always added before it can be closed.
  for (NewSession& item : new_sessions) {
    const ChannelId id = item.id;
    const PeerId peer = item.session->remote_peer();
    const fd_t fd = item.session->fd();
    if (ABSL_PREDICT_FALSE(fd.value() < 0)) {
      LOG(WARNING) << "worker #" << id_ << " rail " << rail_id_
                   << " ignoring session without fd for peer " << peer;
      item.session.reset();
      if (on_channel_closed_ != nullptr) on_channel_closed_(peer, id);
      continue;
    }
    if (ABSL_PREDICT_FALSE(poller_->Register(fd, kChannelEvents, id.value()) <
                           0)) {
      LOG(WARNING) << "worker #" << id_ << " failed to register fd "
                   << fd.value();
      item.session.reset();
      if (on_channel_closed_ != nullptr) on_channel_closed_(peer, id);
      continue;
    }
    auto [it, inserted] =
        sessions_.emplace(id, SessionEntry{.session = std::move(item.session)});
    DCHECK(inserted);
    peer_channels_[peer].push_back(id);
    scheduleTx(id, it->second);
  }

  // 3. Apply caller-requested closes.
  for (const ChannelId id : close_ids) {
    closeSession(id);
  }

  // 4. Schedule TX only on sessions serving peers that received new work.
  for (const PeerId& peer : woken_peers) {
    const auto pit = peer_channels_.find(peer);
    if (pit == peer_channels_.end()) continue;
    for (const ChannelId id : pit->second) {
      const auto sit = sessions_.find(id);
      if (sit != sessions_.end()) scheduleTx(id, sit->second);
    }
  }
}

void Worker::scheduleTx(const ChannelId id, SessionEntry& entry) {
  if (!entry.in_tx_ready && !entry.fatal_error &&
      !entry.session->IsTxBlocked()) {
    entry.in_tx_ready = true;
    tx_ready_.push_back(id);
  }
}

void Worker::scheduleRx(const ChannelId id, SessionEntry& entry) {
  if (!entry.in_rx_ready) {
    entry.in_rx_ready = true;
    rx_ready_.push_back(id);
  }
}

void Worker::driveReadyRx() {
  const size_t count = rx_ready_.size();
  for (size_t i = 0; i < count; ++i) {
    const ChannelId id = rx_ready_.front();
    rx_ready_.pop_front();

    const auto it = sessions_.find(id);
    if (it == sessions_.end()) continue;
    SessionEntry& entry = it->second;
    entry.in_rx_ready = false;

    bool yielded = false;
    if (!entry.session->DriveRx(yielded, entry.peer_closed)) {
      closeSession(id);
      continue;
    }
    if (yielded) {
      // More buffered RX bytes may remain; re-queue behind other ready
      // channels.
      scheduleRx(id, entry);
    } else if (ABSL_PREDICT_FALSE(entry.fatal_error)) {
      // Buffered RX is now drained; safe to tear down on hangup/error.
      closeSession(id);
      continue;
    }
    // Flush ACKs/failure frames generated by RX immediately while the socket is
    // hot, avoiding queueing behind other channels' RX or bulk TX turns. Fall
    // back to scheduling TX if a partial frame is already in flight on this
    // channel.
    if (!entry.fatal_error && entry.session->HasPendingControl()) {
      if (!entry.session->FlushControl()) {
        closeSession(id);
        continue;
      }
      if (entry.session->HasPendingControl()) {
        scheduleTx(id, entry);
      }
    }
  }
}

void Worker::driveReadyTx() {
  const size_t count = tx_ready_.size();
  for (size_t i = 0; i < count; ++i) {
    const ChannelId id = tx_ready_.front();
    tx_ready_.pop_front();

    const auto it = sessions_.find(id);
    if (it == sessions_.end()) continue;
    SessionEntry& entry = it->second;
    entry.in_tx_ready = false;

    if (entry.fatal_error || entry.session->IsTxBlocked()) continue;
    bool yielded = false;
    if (!entry.session->DriveTx(yielded)) {
      closeSession(id);
      continue;
    }
    if (yielded) {
      scheduleTx(id, entry);
    }
  }
}

void Worker::closeSession(const ChannelId id) {
  const auto it = sessions_.find(id);
  if (it == sessions_.end()) return;

  poller_->Unregister(it->second.session->fd());
  const PeerId peer = it->second.session->remote_peer();
  const auto pit = peer_channels_.find(peer);
  if (pit != peer_channels_.end()) {
    auto& ids = pit->second;
    ids.erase(std::remove(ids.begin(), ids.end(), id), ids.end());
    if (ids.empty()) peer_channels_.erase(pit);
  }
  sessions_.erase(it);
  if (on_channel_closed_ != nullptr) {
    on_channel_closed_(peer, id);
  }
}

}  // namespace peregrine::internal
