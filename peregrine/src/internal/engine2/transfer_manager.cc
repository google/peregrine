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
#include "peregrine/src/internal/engine2/post.h"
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
      /*on_channel_ready=*/absl::bind_front(&TransferManager::onChannelReady,
                                            raw),
      /*on_connect_failed=*/absl::bind_front(&TransferManager::onConnectFailed,
                                             raw));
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
      channel_manager_(std::move(channel_manager)),
      schedule_setup_([this](const PeerId& peer, const Handle handle,
                             const TraceContext& trace_ctx) {
        absl::MutexLock lock(setup_mu_);
        if (!setup_stop_) {
          setup_queue_.push_back(SetupRequest{
              .peer = peer,
              .handle = handle,
              .trace_ctx = trace_ctx,
          });
        }
      }) {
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
      workers_.push_back(
          std::make_unique<Worker>(next_worker_id++, rail_id, worker_cpus));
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

  // 3. Destroy workers before peers.
  workers_.clear();
}

void TransferManager::Submit(const PeerId& peer, Post post,
                             std::vector<RequestInfo> req_infos,
                             std::shared_ptr<ActivePost> state) {
  DCHECK(state != nullptr);
  const bool control_only =
      !post.requests.empty() && post.requests[0].op == Op::kRead;

  // 1. Store `state` on `queued` so dropping `queued` on early error releases
  // the TX reference outside locks.
  auto queued = std::make_shared<QueuedPost>();
  queued->state = std::move(state);
  queued->post = std::move(post);
  queued->req_infos = std::move(req_infos);
  queued->control_only = control_only;

  // 2. Serialize the post header.
  const std::optional<size_t> frame_size =
      HeaderUtil::PostInfoFrameSize(queued->req_infos.size());
  if (ABSL_PREDICT_FALSE(!frame_size.has_value())) {
    if (const auto& s = queued->state; s != nullptr) {
      tracker_.Fail(s->peer(), s->handle(), s->is_initiator());
    }
    return;
  }
  queued->post_info.resize(*frame_size);
  if (ABSL_PREDICT_FALSE(!HeaderUtil::SerializePostInfo(
          queued->post.handle, self_.control_plane_listener,
          queued->post.metadata, queued->req_infos,
          absl::MakeSpan(queued->post_info)))) {
    if (const auto& s = queued->state; s != nullptr) {
      tracker_.Fail(s->peer(), s->handle(), s->is_initiator());
    }
    return;
  }

  // 3. Enqueue on the peer (wakes active workers or schedules cold setup).
  getOrCreatePeer(peer).Enqueue(std::move(queued), schedule_setup_);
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
  if (peer_state == nullptr) peer_state = std::make_unique<PeerState>(peer);
  return *peer_state;
}

PeerState* TransferManager::findPeer(const PeerId& peer) {
  absl::MutexLock lock(peers_mu_);
  const auto it = peers_.find(peer);
  return it == peers_.end() ? nullptr : it->second.get();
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
    failPosts(peer_state->AbortSetup());
    return;
  }
  if (host_info->control_plane_listener != req.peer) {
    LOG(WARNING) << "host info for peer " << req.peer << " names "
                 << host_info->control_plane_listener;
    failPosts(peer_state->AbortSetup());
    return;
  }

  const std::vector<ConnectionSpec> specs =
      PlanConnections(config_, self_, *host_info);
  if (specs.empty()) {
    LOG(WARNING) << "no connection plan for peer " << req.peer;
    failPosts(peer_state->AbortSetup());
    return;
  }
  if (!peer_state->OnConnectsStarted(static_cast<int>(specs.size()))) {
    return;  // an inbound channel arrived during lookup
  }
  tracer_.RecordGetPeerHostInfoDone(req.trace_ctx, req.handle);
  static_assert(assumptions::kChannelManagerCallbacksMayRunOnAnyThread);
  for (const ConnectionSpec& spec : specs) {
    channel_manager_->Connect(spec);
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
      worker->id(), [this, &peer_state](PostTracker::ReadReply reply) {
        submitReadReply(peer_state, std::move(reply));
      });
  worker->AddChannel(std::move(session), [this, &peer_state, worker]() {
    // TODO: Also fail already-sent, unacked outgoing posts when channels close
    // before ACKs arrive.
    failPosts(peer_state.OnChannelClosed(worker));
  });
}

void TransferManager::submitReadReply(PeerState& peer_state,
                                      PostTracker::ReadReply reply) {
  auto queued = std::make_shared<QueuedPost>();
  queued->post.handle = reply.state->handle();
  queued->post.requests = std::move(reply.reqs);
  queued->req_infos = std::move(reply.req_infos);
  queued->state = std::move(reply.state);
  peer_state.Enqueue(std::move(queued), schedule_setup_);
}

void TransferManager::onConnectFailed(const PeerId& peer,
                                      const int32_t local_rail_id,
                                      const int32_t remote_rail_id,
                                      absl::Status status) {
  LOG(WARNING) << "failed to connect rail " << local_rail_id << " to rail "
               << remote_rail_id << " of peer " << peer << ": " << status;
  if (PeerState* peer_state = findPeer(peer); peer_state != nullptr) {
    failPosts(peer_state->OnConnectFailed());
  }
}

void TransferManager::failPosts(
    std::vector<std::shared_ptr<QueuedPost>> posts) {
  for (const std::shared_ptr<QueuedPost>& qp : posts) {
    if (qp != nullptr && qp->state != nullptr) {
      const ActivePost& state = *qp->state;
      tracker_.Fail(state.peer(), state.handle(), state.is_initiator());
    }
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
