#include "peregrine/src/internal/engine2/transfer_manager.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/bind_front.h"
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
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/engine2/assumptions.h"
#include "peregrine/src/internal/engine2/channel_manager.h"
#include "peregrine/src/internal/engine2/connection_planner.h"
#include "peregrine/src/internal/engine2/peer_discovery.h"
#include "peregrine/src/internal/engine2/peer_state.h"
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/post_tracker.h"
#include "peregrine/src/internal/engine2/tcp_channel_session.h"
#include "peregrine/src/internal/engine2/worker.h"
#include "peregrine/src/internal/lib/numa.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::internal::engine2 {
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

}  // namespace

std::unique_ptr<TransferManager> TransferManager::Create(
    const Config& config, HostInfo& self, PostTracker& tracker,
    EngineMetrics& metrics, TraceRecorder& tracer,
    GetPeerHostInfoFn get_peer_host_info_fn) {
  if (ABSL_PREDICT_FALSE(!config.IsValid())) {
    LOG(ERROR) << "invalid config";
    return nullptr;
  }
  if (ABSL_PREDICT_FALSE(get_peer_host_info_fn == nullptr)) {
    LOG(ERROR) << "null peer host info lookup";
    return nullptr;
  }
  std::unique_ptr<ChannelManager> channel_manager =
      ChannelManager::Create(config, self, metrics);
  if (ABSL_PREDICT_FALSE(channel_manager == nullptr)) {
    LOG(ERROR) << "failed to create channel manager";
    return nullptr;
  }

  auto tm = absl::WrapUnique(new TransferManager(
      config, self, tracker, metrics, tracer, std::move(get_peer_host_info_fn),
      std::move(channel_manager)));
  TransferManager* const raw = tm.get();
  tm->setup_thread_ = util::Jthread(&TransferManager::setupLoop, raw);
  tm->channel_manager_->Start(
      [raw](const PeerId& peer, const int32_t local_rail_id,
            const int32_t remote_rail_id, std::unique_ptr<Channel> ch) {
        raw->onChannelReady(peer, local_rail_id, remote_rail_id,
                            /*is_outbound=*/false, std::move(ch));
      });
  return tm;
}

TransferManager::TransferManager(
    const Config& config, const HostInfo& self, PostTracker& tracker,
    EngineMetrics& metrics, TraceRecorder& tracer,
    GetPeerHostInfoFn get_peer_host_info_fn,
    std::unique_ptr<ChannelManager> channel_manager)
    : config_(config),
      self_(self),
      tracker_(tracker),
      metrics_(metrics),
      tracer_(tracer),
      get_peer_host_info_fn_(std::move(get_peer_host_info_fn)),
      channel_manager_(std::move(channel_manager)) {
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
    std::unique_ptr<RailWorkers>& pool = rail_workers_[rail_id];
    if (pool == nullptr) pool = std::make_unique<RailWorkers>();
    pool->workers.reserve(pool->workers.size() + workers_per_rail);
    for (size_t i = 0; i < workers_per_rail; ++i) {
      const int worker_id = next_worker_id++;
      workers_.push_back(std::make_unique<Worker>(
          worker_id, rail_id, worker_cpus,
          absl::bind_front(&TransferManager::onChannelClosed, this,
                           worker_id)));
      pool->workers.push_back(workers_.back().get());
    }
  }
}

TransferManager::~TransferManager() {
  // 1. Stop setup thread first while the channel manager is still alive.
  {
    absl::MutexLock lock(setup_mu_);
    setup_stop_ = true;
    setup_queue_.clear();
  }
  if (setup_thread_.joinable()) setup_thread_.join();

  // 2. Stop channel manager so no more callbacks fire into workers or peers.
  channel_manager_.reset();

  // 3. Stop all worker threads before destroying any Worker object, because a
  //    running worker's callbacks may still signal sibling workers via
  //    `PeerState`.
  for (std::unique_ptr<Worker>& worker : workers_) worker->Stop();

  // 4. Destroy workers before peers.
  workers_.clear();
}

void TransferManager::Submit(std::shared_ptr<ActivePost> post,
                             const Metadata& metadata,
                             const absl::Span<const RequestInfo> req_infos) {
  if (ABSL_PREDICT_FALSE(post == nullptr)) return;

  // 1. Serialize the post header before enqueueing on the peer.
  const PeerId peer = post->peer();
  const Handle handle = post->handle();
  const std::optional<size_t> frame_size =
      HeaderUtil::PostInfoFrameSize(req_infos.size());
  if (ABSL_PREDICT_FALSE(!frame_size.has_value())) {
    tracker_.Fail(peer, handle, post->is_initiator());
    return;
  }
  std::vector<Byte> post_info(*frame_size);
  if (ABSL_PREDICT_FALSE(!HeaderUtil::SerializePostInfo(
          handle, self_.control_plane_listener, metadata, req_infos,
          absl::MakeSpan(post_info)))) {
    tracker_.Fail(peer, handle, post->is_initiator());
    return;
  }
  post->SetPostInfo(std::move(post_info));

  // 2. Enqueue on the peer (wakes active workers or schedules cold setup).
  getOrCreatePeer(peer).Enqueue(std::move(post));
}

void TransferManager::Cancel(const PeerId& peer, const Handle handle,
                             const std::optional<bool> is_initiator) {
  if (PeerState* peer_state = findPeer(peer); peer_state != nullptr) {
    peer_state->Purge(handle, is_initiator);
  }
}

size_t TransferManager::NumWorkersForRail(const int32_t rail_id) const {
  const auto it = rail_workers_.find(rail_id);
  return it == rail_workers_.end() ? 0 : it->second->workers.size();
}

PeerState& TransferManager::getOrCreatePeer(const PeerId& peer) {
  absl::MutexLock lock(peers_mu_);
  std::unique_ptr<PeerState>& peer_state = peers_[peer];
  if (peer_state == nullptr) {
    peer_state = std::make_unique<PeerState>(
        peer,
        [this](const PeerId& p, const Handle handle,
               const TraceContext& trace_ctx) {
          scheduleSetup(p, handle, trace_ctx);
        },
        [this](const PeerId& p) { return tracker_.FailPeer(p); });
  }
  return *peer_state;
}

PeerState* TransferManager::findPeer(const PeerId& peer) {
  absl::MutexLock lock(peers_mu_);
  const auto it = peers_.find(peer);
  return it == peers_.end() ? nullptr : it->second.get();
}

void TransferManager::scheduleSetup(const PeerId& peer, const Handle handle,
                                    const TraceContext& trace_ctx) {
  absl::MutexLock lock(setup_mu_);
  if (!setup_stop_) {
    setup_queue_.push_back(SetupRequest{
        .peer = peer,
        .handle = handle,
        .trace_ctx = trace_ctx,
    });
  }
}

void TransferManager::setupLoop() {
  static_assert(assumptions::kPeerHostInfoLookupRunsOnSetupThread);
  while (true) {
    SetupRequest req;
    {
      absl::MutexLock lock(setup_mu_);
      const auto ready = [this]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(setup_mu_) {
        return setup_stop_ || !setup_queue_.empty();
      };
      setup_mu_.Await(absl::Condition(&ready));
      if (setup_stop_) return;
      req = setup_queue_.front();
      setup_queue_.pop_front();
    }
    setupPeer(req);
  }
}

void TransferManager::setupPeer(const SetupRequest& req) {
  PeerState* peer_state = findPeer(req.peer);
  if (ABSL_PREDICT_FALSE(peer_state == nullptr)) return;
  tracer_.RecordConnSetupStart(req.trace_ctx, req.handle,
                               config_.num_conns_per_peer);

  absl::StatusOr<HostInfo> host_info = get_peer_host_info_fn_(req.peer);
  if (!host_info.ok()) {
    LOG(WARNING) << "failed to get host info of peer " << req.peer << ": "
                 << host_info.status();
    peer_state->AbortSetup();
    return;
  }
  if (host_info->control_plane_listener != req.peer) {
    LOG(WARNING) << "host info for peer " << req.peer << " names "
                 << host_info->control_plane_listener;
    peer_state->AbortSetup();
    return;
  }

  const std::vector<ConnectionSpec> specs =
      PlanConnections(config_, self_, *host_info);
  if (specs.empty()) {
    LOG(WARNING) << "no connection plan for peer " << req.peer;
    peer_state->AbortSetup();
    return;
  }
  if (!peer_state->OnConnectsStarted(static_cast<int>(specs.size()))) {
    return;  // an inbound channel arrived during lookup
  }
  tracer_.RecordGetPeerHostInfoDone(req.trace_ctx, req.handle);
  static_assert(assumptions::kChannelManagerCallbacksMayRunOnAnyThread);
  for (const ConnectionSpec& spec : specs) {
    channel_manager_->Connect(
        spec, [this, peer = spec.peer, local_rail_id = spec.local_rail_id,
               remote_rail_id = spec.remote_rail_id](
                  absl::StatusOr<std::unique_ptr<Channel>> ch) {
          if (ch.ok()) {
            onChannelReady(peer, local_rail_id, remote_rail_id,
                           /*is_outbound=*/true, std::move(*ch));
          } else {
            onConnectFailed(peer, local_rail_id, remote_rail_id,
                            std::move(ch).status());
          }
        });
  }
}

void TransferManager::onChannelReady(const PeerId& peer,
                                     const int32_t local_rail_id,
                                     const int32_t /*remote_rail_id*/,
                                     const bool is_outbound,
                                     std::unique_ptr<Channel> ch) {
  static_assert(assumptions::kDuplicateChannelsAllowedOnSimultaneousConnect);
  if (ABSL_PREDICT_FALSE(ch == nullptr)) return;
  Worker* worker = pickWorker(local_rail_id);
  DCHECK(worker != nullptr);
  PeerState& peer_state = getOrCreatePeer(peer);
  if (std::optional<PeerState::SetupTrace> setup =
          peer_state.OnChannelReady(worker, is_outbound);
      setup.has_value()) {
    tracer_.RecordConnSetupDone(setup->trace_ctx, setup->handle,
                                /*num_workers=*/1);
  }
  auto session = std::make_unique<TcpChannelSession>(
      std::move(ch), peer, peer_state.work_queue(), tracker_, metrics_, tracer_,
      worker->id(), [&peer_state](std::shared_ptr<ActivePost> post) {
        peer_state.Enqueue(std::move(post));
      });
  worker->AddChannel(std::move(session));
}

void TransferManager::onChannelClosed(const int worker_id, const PeerId& peer,
                                      ChannelId /*id*/) {
  if (PeerState* peer_state = findPeer(peer); peer_state != nullptr) {
    peer_state->OnChannelClosed(workers_[worker_id].get());
  }
}

void TransferManager::onConnectFailed(const PeerId& peer,
                                      const int32_t local_rail_id,
                                      const int32_t remote_rail_id,
                                      absl::Status status) {
  LOG(WARNING) << "failed to connect rail " << local_rail_id << " to rail "
               << remote_rail_id << " of peer " << peer << ": " << status;
  if (PeerState* peer_state = findPeer(peer); peer_state != nullptr) {
    peer_state->OnConnectFailed();
  }
}

Worker* TransferManager::pickWorker(const int32_t local_rail_id) {
  RailWorkers* pool = nullptr;
  if (const auto it = rail_workers_.find(local_rail_id);
      it != rail_workers_.end() && !it->second->workers.empty()) {
    pool = it->second.get();
  } else if (!rail_workers_.empty() &&
             !rail_workers_.begin()->second->workers.empty()) {
    pool = rail_workers_.begin()->second.get();
  }
  if (pool == nullptr) return nullptr;
  const size_t idx = pool->next.fetch_add(1, std::memory_order_relaxed);
  return pool->workers[idx % pool->workers.size()];
}

}  // namespace peregrine::internal::engine2
