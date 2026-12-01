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
#include "peregrine/src/internal/engine2/assumptions.h"
#include "peregrine/src/internal/engine2/channel_manager.h"
#include "peregrine/src/internal/engine2/connection_planner.h"
#include "peregrine/src/internal/engine2/peer_discovery.h"
#include "peregrine/src/internal/engine2/peer_state.h"
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/tcp_channel_session.h"
#include "peregrine/src/internal/engine2/worker.h"
#include "peregrine/src/internal/lib/numa.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/request/request_tracker.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::internal::engine2 {
namespace {

constexpr int kMaxWorkers = 16;

}  // namespace

std::unique_ptr<TransferManager> TransferManager::Create(
    const Config& config, const HostInfo& self, RequestTracker& outgoing,
    RequestTracker& incoming, EngineMetrics& metrics, TraceRecorder& tracer,
    GetPeerHostInfoFn get_peer_host_info_fn,
    std::unique_ptr<ChannelManager> channel_manager) {
  if (ABSL_PREDICT_FALSE(!config.IsValid())) {
    LOG(ERROR) << "invalid config";
    return nullptr;
  }
  if (ABSL_PREDICT_FALSE(get_peer_host_info_fn == nullptr)) {
    LOG(ERROR) << "null peer host info lookup";
    return nullptr;
  }
  if (ABSL_PREDICT_FALSE(channel_manager == nullptr)) {
    LOG(ERROR) << "null channel manager";
    return nullptr;
  }
  return absl::WrapUnique(new TransferManager(
      config, self, outgoing, incoming, metrics, tracer,
      std::move(get_peer_host_info_fn), std::move(channel_manager)));
}

TransferManager::TransferManager(
    const Config& config, const HostInfo& self, RequestTracker& outgoing,
    RequestTracker& incoming, EngineMetrics& metrics, TraceRecorder& tracer,
    GetPeerHostInfoFn get_peer_host_info_fn,
    std::unique_ptr<ChannelManager> channel_manager)
    : config_(config),
      self_(self),
      outgoing_(outgoing),
      incoming_(incoming),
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
  NumaCpuAssigner cpu_assigner;
  const std::vector<int32_t> rails = ActiveRailIds(self_);
  const size_t total_workers = std::max<size_t>(
      rails.size(), std::clamp(config_.num_conns_per_peer, 1, kMaxWorkers));
  workers_.reserve(total_workers);
  for (size_t i = 0; i < total_workers; ++i) {
    const int32_t rail_id = rails[i % rails.size()];
    const int cpu_id = cpu_assigner.NextCpu(NumaNodeForRail(self_, rail_id));
    workers_.push_back(
        std::make_unique<Worker>(static_cast<int>(i), rail_id, cpu_id));
    std::unique_ptr<RailWorkers>& pool = rail_workers_[rail_id];
    if (pool == nullptr) pool = std::make_unique<RailWorkers>();
    pool->workers.push_back(workers_.back().get());
  }

  channel_manager_->Start(
      [this](const PeerId& peer, int32_t local_rail_id,
             int32_t /*remote_rail_id*/, bool is_outbound,
             std::unique_ptr<Channel> ch) {
        onChannelReady(peer, local_rail_id, is_outbound, std::move(ch));
      },
      [this](const PeerId& peer, int32_t local_rail_id, int32_t remote_rail_id,
             absl::Status status) {
        onConnectFailed(peer, local_rail_id, remote_rail_id, std::move(status));
      });

  setup_thread_ = util::Jthread([this] { setupLoop(); });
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
                             const bool send_post_info) {
  const Handle handle = post.handle;
  // Initiator reads send only the post header once; no local TX payload is
  // read, so they skip outgoing pinning below.
  const bool control_only =
      !post.requests.empty() && post.requests[0].op == Op::kRead;
  DCHECK(!control_only || send_post_info);

  // 1. Build the queued post and serialize the post header when needed.
  auto raw = std::make_unique<QueuedPost>(QueuedPost{
      .post = std::move(post),
      .req_infos = std::move(req_infos),
      .control_only = control_only,
  });
  if (send_post_info) {
    const std::optional<size_t> frame_size =
        HeaderUtil::PostInfoFrameSize(raw->req_infos.size());
    if (ABSL_PREDICT_FALSE(!frame_size.has_value())) {
      failHandles({handle});
      return;
    }
    raw->post_info.resize(*frame_size);
    if (ABSL_PREDICT_FALSE(!HeaderUtil::SerializePostInfo(
            raw->post.handle, self_.control_plane_listener, raw->post.metadata,
            raw->req_infos, absl::MakeSpan(raw->post_info)))) {
      failHandles({handle});
      return;
    }
  }

  // 2. Pin outgoing payload posts until all worker references drop.
  std::shared_ptr<QueuedPost> queued;
  if (control_only) {
    queued = std::move(raw);
  } else {
    outgoing_.Pin(handle);
    queued = std::shared_ptr<QueuedPost>(
        raw.release(), [&outgoing = outgoing_, handle](QueuedPost* p) {
          delete p;
          outgoing.Unpin(handle);
        });
  }

  // 3. Enqueue on the peer (wakes active workers or schedules cold setup).
  getOrCreatePeer(peer).Enqueue(std::move(queued), schedule_setup_);
}

void TransferManager::Cancel(const PeerId& peer, const Handle handle) {
  if (PeerState* peer_state = findPeer(peer); peer_state != nullptr) {
    peer_state->Purge(handle);
  }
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
    failHandles(peer_state->AbortSetup());
    return;
  }
  if (host_info->control_plane_listener != req.peer) {
    LOG(WARNING) << "host info for peer " << req.peer << " names "
                 << host_info->control_plane_listener;
    failHandles(peer_state->AbortSetup());
    return;
  }

  const std::vector<ConnectionSpec> specs =
      PlanConnections(config_, self_, *host_info);
  if (specs.empty()) {
    LOG(WARNING) << "no connection plan for peer " << req.peer;
    failHandles(peer_state->AbortSetup());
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
      std::move(ch), peer, peer_state.work_queue(), outgoing_, incoming_,
      metrics_, tracer_, worker->id());
  worker->AddChannel(std::move(session), [this, &peer_state, worker]() {
    // TODO(b/503756862): Also fail already-sent, unacked outgoing posts when
    // channels close before ACKs arrive.
    failHandles(peer_state.OnChannelClosed(worker));
  });
}

void TransferManager::onConnectFailed(const PeerId& peer,
                                      const int32_t local_rail_id,
                                      const int32_t remote_rail_id,
                                      absl::Status status) {
  LOG(WARNING) << "failed to connect rail " << local_rail_id << " to rail "
               << remote_rail_id << " of peer " << peer << ": " << status;
  if (PeerState* peer_state = findPeer(peer); peer_state != nullptr) {
    failHandles(peer_state->OnConnectFailed());
  }
}

void TransferManager::failHandles(const std::vector<Handle>& handles) {
  // Write posts live in the outgoing tracker; initiator reads live in the
  // incoming tracker.
  for (const Handle handle : handles) {
    if (!outgoing_.Fail(handle, Status::kFailure, {}, &metrics_.write.errors)) {
      incoming_.Fail(handle, Status::kFailure, {}, &metrics_.read.errors);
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
