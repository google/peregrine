#include "peregrine/src/internal/engine2/peer_connector.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/bind_front.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/engine2/assumptions.h"
#include "peregrine/src/internal/engine2/channel_manager.h"
#include "peregrine/src/internal/engine2/connection_planner.h"
#include "peregrine/src/internal/engine2/peer_discovery.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::internal::engine2 {

std::unique_ptr<PeerConnector> PeerConnector::Create(
    const Config& config, HostInfo& self, EngineMetrics& metrics,
    TraceRecorder& tracer, GetPeerHostInfoFn get_peer_host_info_fn,
    InvalidatePeerHostInfoFn invalidate_peer_host_info_fn) {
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
  return absl::WrapUnique(new PeerConnector(
      config, self, tracer, std::move(get_peer_host_info_fn),
      std::move(invalidate_peer_host_info_fn), std::move(channel_manager)));
}

PeerConnector::PeerConnector(
    const Config& config, const HostInfo& self, TraceRecorder& tracer,
    GetPeerHostInfoFn get_peer_host_info_fn,
    InvalidatePeerHostInfoFn invalidate_peer_host_info_fn,
    std::unique_ptr<ChannelManager> channel_manager)
    : config_(config),
      self_(self),
      tracer_(tracer),
      get_peer_host_info_fn_(std::move(get_peer_host_info_fn)),
      invalidate_peer_host_info_fn_(std::move(invalidate_peer_host_info_fn)),
      channel_manager_(std::move(channel_manager)) {}

PeerConnector::~PeerConnector() { Stop(); }

void PeerConnector::Start(OnChannelReadyFn on_channel_ready,
                          OnCloseChannelsFn on_close_channels,
                          OnPeerDeadFn on_peer_dead) {
  DCHECK(on_channel_ready != nullptr);
  DCHECK(on_close_channels != nullptr);
  DCHECK(on_peer_dead != nullptr);
  DCHECK(on_channel_ready_ == nullptr) << "Start() called twice";
  on_channel_ready_ = std::move(on_channel_ready);
  on_close_channels_ = std::move(on_close_channels);
  on_peer_dead_ = std::move(on_peer_dead);

  channel_manager_->Start(
      absl::bind_front(&PeerConnector::onInboundChannel, this));
  lookup_thread_ = util::Jthread(&PeerConnector::lookupLoop, this);
  control_thread_ = util::Jthread(&PeerConnector::controlLoop, this);
}

void PeerConnector::Stop() {
  // 1. Signal both background loops to stop before joining so the lookup thread
  //    does not start a new blocking lookup while waiting for the control loop.
  {
    absl::MutexLock lock(control_mu_);
    control_stop_ = true;
  }
  {
    absl::MutexLock lock(lookup_mu_);
    lookup_stop_ = true;
    lookup_queue_.clear();
  }

  // 2. Join the control thread first while lookup and channel manager are still
  //    alive, then join the lookup thread (any late result drops on
  //    `control_stop_`).
  if (control_thread_.joinable()) control_thread_.join();
  if (lookup_thread_.joinable()) lookup_thread_.join();

  // 3. Stop the channel manager so no more inbound or connect callbacks fire.
  channel_manager_.reset();

  // 4. Drop any unconsumed control events and buffered channels.
  {
    absl::MutexLock lock(control_mu_);
    control_queue_.clear();
  }
  peer_conns_.clear();
}

void PeerConnector::RequestConnect(const PeerId& peer, const Handle handle,
                                   const TraceContext& trace_ctx) {
  if (ABSL_PREDICT_FALSE(!peer.HasNonzeroIpPort())) return;
  enqueueControlEvent(NeedConnectEvent{
      .peer = peer,
      .handle = handle,
      .trace_ctx = trace_ctx,
  });
}

void PeerConnector::OnChannelClosed(const PeerId& peer, const ChannelId id) {
  enqueueControlEvent(ChannelClosedEvent{.peer = peer, .id = id});
}

void PeerConnector::enqueueControlEvent(ControlEvent event) {
  absl::MutexLock lock(control_mu_);
  if (!control_stop_) {
    control_queue_.push_back(std::move(event));
  }
}

void PeerConnector::scheduleLookup(const PeerId& peer, const uint64_t epoch) {
  absl::MutexLock lock(lookup_mu_);
  if (!lookup_stop_) {
    lookup_queue_.push_back(LookupRequest{.peer = peer, .epoch = epoch});
  }
}

void PeerConnector::lookupLoop() {
  static_assert(assumptions::kPeerHostInfoLookupRunsOnSetupThread);
  while (true) {
    LookupRequest req;
    {
      absl::MutexLock lock(lookup_mu_);
      const auto ready = [this]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(lookup_mu_) {
        return lookup_stop_ || !lookup_queue_.empty();
      };
      lookup_mu_.Await(absl::Condition(&ready));
      if (lookup_stop_) return;
      req = lookup_queue_.front();
      lookup_queue_.pop_front();
    }
    absl::StatusOr<HostInfo> host_info = get_peer_host_info_fn_(req.peer);
    enqueueControlEvent(HostInfoResolvedEvent{
        .peer = req.peer,
        .epoch = req.epoch,
        .host_info = std::move(host_info),
    });
  }
}

void PeerConnector::controlLoop() {
  while (true) {
    std::deque<ControlEvent> batch;
    {
      absl::MutexLock lock(control_mu_);
      const auto ready = [this]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(control_mu_) {
        return control_stop_ || !control_queue_.empty();
      };
      control_mu_.Await(absl::Condition(&ready));
      if (control_stop_) return;
      batch.swap(control_queue_);
    }
    for (ControlEvent& event : batch) {
      std::visit([this](auto& ev) { handleEvent(std::move(ev)); }, event);
    }
  }
}

void PeerConnector::handleEvent(NeedConnectEvent event) {
  auto [it, inserted] = peer_conns_.try_emplace(event.peer);
  PeerConn& conn = it->second;
  if (inserted) {
    conn.epoch = next_epoch_++;
  } else if (conn.state != PeerConn::State::kIdle) {
    return;
  }

  conn.state = PeerConn::State::kResolving;
  if (event.trace_ctx.is_traced) {
    conn.setup_trace =
        SetupTrace{.handle = event.handle, .trace_ctx = event.trace_ctx};
  }
  tracer_.RecordConnSetupStart(event.trace_ctx, event.handle,
                               config_.num_conns_per_peer);
  scheduleLookup(event.peer, conn.epoch);
}

void PeerConnector::handleEvent(HostInfoResolvedEvent event) {
  const auto it = peer_conns_.find(event.peer);
  if (it == peer_conns_.end()) return;
  PeerConn& conn = it->second;
  if (event.epoch != conn.epoch || conn.state != PeerConn::State::kResolving) {
    return;
  }

  if (!event.host_info.ok()) {
    LOG(WARNING) << "failed to get host info of peer " << event.peer << ": "
                 << event.host_info.status();
    teardownPeer(event.peer);
    return;
  }
  if (event.host_info->control_plane_listener != event.peer) {
    LOG(WARNING) << "host info for peer " << event.peer << " names "
                 << event.host_info->control_plane_listener;
    teardownPeer(event.peer);
    return;
  }

  const std::vector<ConnectionSpec> specs =
      PlanConnections(config_, self_, *event.host_info);
  if (specs.empty()) {
    LOG(WARNING) << "no connection plan for peer " << event.peer;
    teardownPeer(event.peer);
    return;
  }

  if (conn.setup_trace.has_value()) {
    tracer_.RecordGetPeerHostInfoDone(conn.setup_trace->trace_ctx,
                                      conn.setup_trace->handle);
  }
  conn.state = PeerConn::State::kConnecting;
  conn.pending_connects = static_cast<int>(specs.size());

  static_assert(assumptions::kChannelManagerCallbacksMayRunOnAnyThread);
  const uint64_t epoch = conn.epoch;
  for (const ConnectionSpec& spec : specs) {
    channel_manager_->Connect(
        spec,
        [this, peer = spec.peer, epoch, local_rail_id = spec.local_rail_id,
         remote_rail_id =
             spec.remote_rail_id](absl::StatusOr<std::unique_ptr<Channel>> ch) {
          enqueueControlEvent(ConnectDoneEvent{
              .peer = peer,
              .epoch = epoch,
              .local_rail_id = local_rail_id,
              .remote_rail_id = remote_rail_id,
              .channel = std::move(ch),
          });
        });
  }
}

void PeerConnector::handleEvent(ConnectDoneEvent event) {
  const auto it = peer_conns_.find(event.peer);
  if (it == peer_conns_.end()) return;
  PeerConn& conn = it->second;
  if (event.epoch != conn.epoch) return;

  if (conn.pending_connects > 0) --conn.pending_connects;
  if (!event.channel.ok()) {
    LOG(WARNING) << "failed to connect rail " << event.local_rail_id
                 << " to rail " << event.remote_rail_id << " of peer "
                 << event.peer << ": " << event.channel.status();
    if (conn.channels.empty() && conn.pending_connects == 0) {
      teardownPeer(event.peer);
    }
    return;
  }
  if (ABSL_PREDICT_FALSE(*event.channel == nullptr)) {
    if (conn.channels.empty() && conn.pending_connects == 0) {
      teardownPeer(event.peer);
    }
    return;
  }

  onChannelReady(event.peer, conn, event.local_rail_id,
                 std::move(*event.channel));
  if (conn.channels.empty() && conn.pending_connects == 0) {
    teardownPeer(event.peer);
  }
}

void PeerConnector::handleEvent(InboundChannelEvent event) {
  static_assert(assumptions::kDuplicateChannelsAllowedOnSimultaneousConnect);
  if (ABSL_PREDICT_FALSE(event.channel == nullptr ||
                         !event.peer.HasNonzeroIpPort())) {
    return;
  }
  auto [it, inserted] = peer_conns_.try_emplace(event.peer);
  PeerConn& conn = it->second;
  if (inserted) conn.epoch = next_epoch_++;
  if (conn.state == PeerConn::State::kClosing) {
    const size_t max_pending_inbound =
        static_cast<size_t>(config_.num_conns_per_peer) * 2;
    if (conn.pending_inbound.size() >= max_pending_inbound) {
      LOG_EVERY_N_SEC(WARNING, 1)
          << "dropping excess inbound channel for closing peer " << event.peer;
      return;
    }
    conn.pending_inbound.push_back(std::move(event));
    return;
  }
  onChannelReady(event.peer, conn, event.local_rail_id,
                 std::move(event.channel));
}

void PeerConnector::handleEvent(ChannelClosedEvent event) {
  const auto it = peer_conns_.find(event.peer);
  if (it == peer_conns_.end()) return;
  PeerConn& conn = it->second;
  if (conn.channels.erase(event.id) == 0) return;

  if (conn.channels.empty()) {
    std::vector<InboundChannelEvent> pending_inbound =
        std::move(conn.pending_inbound);
    teardownPeer(event.peer);
    for (InboundChannelEvent& inbound : pending_inbound) {
      handleEvent(std::move(inbound));
    }
    return;
  }

  // Fate-sharing: fence stale async completions and ask the caller to close
  // remaining sibling channels before finalizing teardown once all close.
  if (conn.state != PeerConn::State::kClosing) {
    conn.epoch = next_epoch_++;
    conn.state = PeerConn::State::kClosing;
    conn.pending_connects = 0;
    conn.setup_trace.reset();
    on_close_channels_(event.peer);
  }
}

void PeerConnector::onChannelReady(const PeerId& peer, PeerConn& conn,
                                   const int32_t local_rail_id,
                                   std::unique_ptr<Channel> ch) {
  const ChannelId id = on_channel_ready_(peer, local_rail_id, std::move(ch));
  if (ABSL_PREDICT_FALSE(id == kInvalidChannelId)) {
    if (conn.state == PeerConn::State::kIdle) peer_conns_.erase(peer);
    return;
  }

  conn.channels.insert(id);
  conn.state = PeerConn::State::kReady;

  if (conn.setup_trace.has_value()) {
    tracer_.RecordConnSetupDone(conn.setup_trace->trace_ctx,
                                conn.setup_trace->handle, /*num_workers=*/1);
    conn.setup_trace.reset();
  }
}

void PeerConnector::teardownPeer(const PeerId peer) {
  peer_conns_.erase(peer);
  if (invalidate_peer_host_info_fn_ != nullptr) {
    invalidate_peer_host_info_fn_(peer);
  }
  on_peer_dead_(peer);
}

void PeerConnector::onInboundChannel(const PeerId& peer,
                                     const int32_t local_rail_id,
                                     const int32_t remote_rail_id,
                                     std::unique_ptr<Channel> ch) {
  enqueueControlEvent(InboundChannelEvent{
      .peer = peer,
      .local_rail_id = local_rail_id,
      .remote_rail_id = remote_rail_id,
      .channel = std::move(ch),
  });
}

}  // namespace peregrine::internal::engine2
