#include "peregrine/src/internal/engine/transfer_manager.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/inlined_vector.h"
#include "absl/functional/bind_front.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/chunk/header_flatbuf.h"
#include "peregrine/src/internal/engine/active_post.h"
#include "peregrine/src/internal/engine/assumptions.h"
#include "peregrine/src/internal/engine/connection_planner.h"
#include "peregrine/src/internal/engine/peer_connector.h"
#include "peregrine/src/internal/engine/peer_discovery.h"
#include "peregrine/src/internal/engine/post_tracker.h"
#include "peregrine/src/internal/engine/tcp_channel_session.h"
#include "peregrine/src/internal/engine/worker.h"
#include "peregrine/src/internal/lib/numa.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"

namespace peregrine::internal {
namespace {

// Target workers per real NIC rail to saturate high-bandwidth (e.g. 200 Gbps)
// links without pinning individual RX threads at 100% CPU under flow skew.
// Unused workers sleep in `epoll_wait`, and keeping the pool fixed after
// construction lets `pickWorker()` stay lock-free. Capped by available CPUs on
// the rail's NUMA node (or process cpuset) so smaller hosts do not
// oversubscribe cores.
constexpr size_t kWorkersPerRail = 16;

// Lightweight per-rail worker target for loopback / local tests.
constexpr size_t kLoopbackWorkersPerRail = 2;

size_t TargetWorkersForRail(const bool is_loopback,
                            const std::vector<int>& numa_cpus) {
  if (is_loopback) return kLoopbackWorkersPerRail;
  if (!numa_cpus.empty()) return std::min(kWorkersPerRail, numa_cpus.size());
  const size_t allowed = GetAllowedCpus().size();
  return allowed > 0 ? std::min(kWorkersPerRail, allowed) : kWorkersPerRail;
}

// Reorders a peer's wake list into interleaved rounds of one worker per rail
// (`[R0_0, R1_0, ..., R0_1, R1_1, ...]`) so rotating wakes alternate across
// NICs regardless of connection arrival or removal order.
void InterleaveByRail(absl::InlinedVector<Worker*, 16>& workers) {
  // Up to two workers are already alternating across rails.
  if (workers.size() <= 2) return;

  // Group workers into contiguous runs per rail (ordered by ID within a rail).
  std::sort(workers.begin(), workers.end(),
            [](const Worker* a, const Worker* b) {
              return std::pair(a->rail_id(), a->id()) <
                     std::pair(b->rail_id(), b->id());
            });

  // Record the `[cur, end)` slice for each distinct rail run.
  absl::InlinedVector<std::pair<size_t, size_t>, 8> rails;
  for (size_t i = 0; i < workers.size();) {
    size_t j = i + 1;
    while (j < workers.size() &&
           workers[j]->rail_id() == workers[i]->rail_id()) {
      ++j;
    }
    rails.emplace_back(i, j);
    i = j;
  }
  if (rails.size() <= 1) return;

  // Round-robin peel one worker from each rail slice until all are placed.
  absl::InlinedVector<Worker*, 16> out;
  out.reserve(workers.size());
  while (out.size() < workers.size()) {
    for (auto& [cur, end] : rails) {
      if (cur < end) out.push_back(workers[cur++]);
    }
  }
  workers = std::move(out);
}

}  // namespace

std::unique_ptr<TransferManager> TransferManager::Create(
    const Config& config, HostInfo& self, EngineMetrics& metrics,
    TraceRecorder& tracer, GetPeerHostInfoFn get_peer_host_info_fn,
    RecvPostCallback recv_post_callback,
    ResolveAddrCallback resolve_addr_callback,
    InvalidatePeerHostInfoFn invalidate_peer_host_info_fn) {
  std::unique_ptr<PeerConnector> peer_connector = PeerConnector::Create(
      config, self, metrics, tracer, std::move(get_peer_host_info_fn),
      std::move(invalidate_peer_host_info_fn));
  if (ABSL_PREDICT_FALSE(peer_connector == nullptr)) {
    LOG(ERROR) << "failed to create peer connector";
    return nullptr;
  }

  auto tm = absl::WrapUnique(new TransferManager(
      self, metrics, tracer, std::move(recv_post_callback),
      std::move(resolve_addr_callback), std::move(peer_connector)));
  if (ABSL_PREDICT_FALSE(!tm->initWorkers())) {
    LOG(ERROR) << "failed to initialize workers";
    return nullptr;
  }
  TransferManager* const raw = tm.get();
  tm->peer_connector_->Start(
      absl::bind_front(&TransferManager::onChannelReady, raw),
      absl::bind_front(&TransferManager::onCloseChannels, raw),
      absl::bind_front(&TransferManager::onPeerDead, raw));
  return tm;
}

TransferManager::TransferManager(const HostInfo& self, EngineMetrics& metrics,
                                 TraceRecorder& tracer,
                                 RecvPostCallback recv_cb,
                                 ResolveAddrCallback resolve_cb,
                                 std::unique_ptr<PeerConnector> peer_connector)
    : self_(self),
      metrics_(metrics),
      tracer_(tracer),
      recv_cb_(std::move(recv_cb)),
      resolve_cb_(std::move(resolve_cb)),
      peer_connector_(std::move(peer_connector)) {}

bool TransferManager::initWorkers() {
  const bool is_loopback =
      self_.control_plane_listener.GetIpAddr().IsLoopback();
  const std::vector<int32_t> rails = ActiveRailIds(self_);

  // Pin workers to their rail's full NUMA-node CPU mask rather than 1:1 cores
  // so we preserve NUMA locality while avoiding hard collisions with NIC IRQ
  // cores and co-located Peregrine instances. Revisit excluding NIC IRQ CPUs
  // from the mask if softirq wake-affine contention or migration jitter
  // appears in profiles.
  absl::flat_hash_map<int, std::vector<int>> numa_cpus;
  int next_worker_id = 0;
  for (const int32_t rail_id : rails) {
    const int numa_node = NumaNodeForRail(self_, rail_id);
    auto [it, inserted] = numa_cpus.try_emplace(numa_node);
    if (inserted) it->second = GetNumaCpus(numa_node);
    const std::vector<int>& worker_cpus = it->second;
    const size_t workers_per_rail =
        TargetWorkersForRail(is_loopback, worker_cpus);
    std::vector<Worker*>& pool = rail_workers_[rail_id];
    pool.reserve(pool.size() + workers_per_rail);
    for (size_t i = 0; i < workers_per_rail; ++i) {
      std::unique_ptr<Worker> worker =
          Worker::Create(next_worker_id++, rail_id, worker_cpus,
                         absl::bind_front(&PeerConnector::OnChannelClosed,
                                          peer_connector_.get()));
      if (ABSL_PREDICT_FALSE(worker == nullptr)) return false;
      pool.push_back(worker.get());
      workers_.push_back(std::move(worker));
    }
  }
  worker_load_.assign(workers_.size(), 0);
  return true;
}

TransferManager::~TransferManager() {
  // 1. Stop connector threads and channel manager while workers and peer queues
  //    are still alive so no further lifecycle callbacks fire.
  peer_connector_->Stop();

  // 2. Stop all worker threads before destroying any worker object, because a
  //    running worker's read-reply path may still wake sibling workers.
  for (std::unique_ptr<Worker>& worker : workers_) worker->Stop();
  workers_.clear();

  // 3. Destroy connector before peer queues.
  peer_connector_.reset();
}

absl::StatusOr<std::shared_ptr<ActivePost>> TransferManager::AddInitiator(
    const PeerId& peer, const Handle handle,
    const absl::Span<const Request> reqs,
    const absl::Span<const RequestInfo> req_infos,
    ActivePost::OnDone on_complete, const uint64_t start_mono_us,
    const TraceContext& trace_ctx) {
  if (ABSL_PREDICT_FALSE(!peer.HasNonzeroIpPort())) {
    return absl::InvalidArgumentError("invalid peer endpoint");
  }
  return getOrCreatePeerState(peer).tracker.AddInitiator(
      handle, reqs, req_infos, std::move(on_complete), start_mono_us,
      trace_ctx);
}

void TransferManager::Submit(std::shared_ptr<ActivePost> post,
                             const Metadata& metadata,
                             const absl::Span<const RequestInfo> req_infos) {
  if (ABSL_PREDICT_FALSE(post == nullptr)) return;

  // 1. Serialize the post header before enqueueing on the peer.
  const PeerId peer = post->peer();
  const Handle handle = post->handle();
  PeerState& state = getOrCreatePeerState(peer);
  const std::optional<size_t> frame_size =
      HeaderUtil::PostInfoFrameSize(req_infos.size());
  if (ABSL_PREDICT_FALSE(!frame_size.has_value())) {
    state.tracker.Fail(handle, post->is_initiator());
    return;
  }
  std::vector<Byte> post_info(*frame_size);
  if (ABSL_PREDICT_FALSE(!HeaderUtil::SerializePostInfo(
          handle, self_.control_plane_listener, metadata, req_infos,
          absl::MakeSpan(post_info)))) {
    state.tracker.Fail(handle, post->is_initiator());
    return;
  }
  post->SetPostInfo(std::move(post_info));

  // 2. Enqueue on the peer's hot-path queue and wake active workers or request
  //    cold-start connection setup.
  enqueuePost(state, peer, std::move(post));
}

void TransferManager::Cancel(const PeerId& peer, const Handle handle,
                             const std::optional<bool> is_initiator) {
  if (PeerState* state = findPeerState(peer); state != nullptr) {
    state->work_queue.Purge(handle, is_initiator);
  }
}

size_t TransferManager::NumWorkersForRail(const int32_t rail_id) const {
  const auto it = rail_workers_.find(rail_id);
  return it == rail_workers_.end() ? 0 : it->second.size();
}

TransferManager::PeerState& TransferManager::getOrCreatePeerState(
    const PeerId& peer) {
  {
    absl::ReaderMutexLock lock(peer_states_mu_);
    if (const auto it = peer_states_.find(peer); it != peer_states_.end()) {
      return *it->second;
    }
  }
  absl::MutexLock lock(peer_states_mu_);
  std::unique_ptr<PeerState>& state = peer_states_[peer];
  if (state == nullptr) {
    state = std::make_unique<PeerState>(
        peer, metrics_, tracer_, &recv_cb_, &resolve_cb_,
        absl::HashOf(self_.control_plane_listener, peer));
  }
  return *state;
}

TransferManager::PeerState* TransferManager::findPeerState(const PeerId& peer) {
  absl::ReaderMutexLock lock(peer_states_mu_);
  const auto it = peer_states_.find(peer);
  return it == peer_states_.end() ? nullptr : it->second.get();
}

void TransferManager::enqueuePost(PeerState& state, const PeerId& peer,
                                  std::shared_ptr<ActivePost> post) {
  const Handle handle = post->handle();
  const TraceContext trace_ctx = post->trace_ctx();
  absl::InlinedVector<Worker*, 16> to_wake;
  size_t wake_start = 0;
  bool need_connect = false;
  {
    absl::MutexLock lock(state.mu);
    // Skip posts already failed by a concurrent teardown between registration
    // and enqueue; `post` drops after `state.mu` releases.
    if (ABSL_PREDICT_FALSE(!post->IsInProgress())) return;
    state.work_queue.Enqueue(std::move(post));
    to_wake.assign(state.workers.begin(), state.workers.end());
    if (!to_wake.empty()) {
      wake_start = state.next_wake++ % to_wake.size();
    } else if (!state.connect_requested) {
      state.connect_requested = true;
      need_connect = true;
    }
  }
  if (need_connect) {
    peer_connector_->RequestConnect(peer, handle, trace_ctx);
  } else {
    const size_t n = to_wake.size();
    for (size_t i = 0; i < n; ++i) {
      to_wake[(wake_start + i) % n]->Wake(peer);
    }
  }
}

ChannelId TransferManager::onChannelReady(const PeerId& peer,
                                          const int32_t local_rail_id,
                                          std::unique_ptr<Channel> ch) {
  Worker* worker = pickWorker(peer, local_rail_id);
  DCHECK(worker != nullptr);
  PeerState& state = getOrCreatePeerState(peer);

  // Publish the worker on the hot-path wake list before handing off the
  // session so any concurrent submit either precedes `AddChannel()`'s initial
  // TX schedule or observes this worker and wakes it.
  {
    absl::MutexLock lock(state.mu);
    if (std::find(state.workers.begin(), state.workers.end(), worker) ==
        state.workers.end()) {
      state.workers.push_back(worker);
      if (rail_workers_.size() > 1) InterleaveByRail(state.workers);
    }
    state.connect_requested = false;
  }

  auto session = std::make_unique<TcpChannelSession>(
      std::move(ch), peer, state.work_queue, state.tracker, metrics_, tracer_,
      worker->id(), [this, &state, peer](std::shared_ptr<ActivePost> post) {
        enqueuePost(state, peer, std::move(post));
      });
  const ChannelId id = worker->AddChannel(std::move(session));
  DCHECK_NE(id, kInvalidChannelId);
  ++worker_load_[worker->id()];
  peer_channels_[peer].emplace_back(id, worker);
  return id;
}

void TransferManager::onCloseChannels(const PeerId& peer) {
  if (const auto it = peer_channels_.find(peer); it != peer_channels_.end()) {
    for (const auto& [id, worker] : it->second) {
      worker->CloseChannel(id);
      DCHECK_GT(worker_load_[worker->id()], 0);
      --worker_load_[worker->id()];
    }
    peer_channels_.erase(it);
  }
}

void TransferManager::onPeerDead(const PeerId& peer) {
  static_assert(assumptions::kSetupFailuresAbortQueuedPosts);
  if (const auto it = peer_channels_.find(peer); it != peer_channels_.end()) {
    for (const auto& [id, worker] : it->second) {
      DCHECK_GT(worker_load_[worker->id()], 0);
      --worker_load_[worker->id()];
    }
    peer_channels_.erase(it);
  }
  if (PeerState* state = findPeerState(peer); state != nullptr) {
    // Declared before the lock so `~ActivePost()` callbacks run unlocked.
    std::vector<std::shared_ptr<ActivePost>> to_drop;
    {
      absl::MutexLock lock(state->mu);
      state->workers.clear();
      state->connect_requested = false;
      to_drop = state->work_queue.Drain();
      std::vector<std::shared_ptr<ActivePost>> evicted =
          state->tracker.FailAll();
      to_drop.insert(to_drop.end(), std::make_move_iterator(evicted.begin()),
                     std::make_move_iterator(evicted.end()));
    }
  }
}

Worker* TransferManager::pickWorker(const PeerId& peer,
                                    const int32_t local_rail_id) {
  const std::vector<Worker*>* pool = nullptr;
  if (const auto it = rail_workers_.find(local_rail_id);
      it != rail_workers_.end() && !it->second.empty()) {
    pool = &it->second;
  } else if (!rail_workers_.empty() && !rail_workers_.begin()->second.empty()) {
    pool = &rail_workers_.begin()->second;
  }
  if (pool == nullptr) return nullptr;

  absl::InlinedVector<size_t, kWorkersPerRail * 2> peer_conns(workers_.size(),
                                                              0);
  for (const auto& [id, w] : peer_channels_[peer]) ++peer_conns[w->id()];

  Worker* best = nullptr;
  std::pair<size_t, size_t> best_key;
  for (Worker* w : *pool) {
    const std::pair<size_t, size_t> key{peer_conns[w->id()],
                                        worker_load_[w->id()]};
    if (best == nullptr || key < best_key) {
      best = w;
      best_key = key;
    }
  }
  return best;
}

}  // namespace peregrine::internal
