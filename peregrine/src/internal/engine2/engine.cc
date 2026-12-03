#include "peregrine/src/internal/engine2/engine.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/optimization.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/random/random.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/assumptions.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine2/assumptions.h"
#include "peregrine/src/internal/engine2/channel_manager.h"
#include "peregrine/src/internal/engine2/peer_discovery.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/post_tracker.h"
#include "peregrine/src/internal/engine2/transfer_manager.h"
#include "peregrine/src/internal/nic/nic_inventory.h"
#include "peregrine/src/internal/trace/chrome_trace_exporter.h"
#include "peregrine/src/util/clock.h"
#include "peregrine/src/util/util.h"

namespace peregrine::internal::engine2 {
namespace {

template <typename T>
T RandomStart() {
  absl::BitGen bitgen;
  return util::Random<T>(bitgen);
}

// Returns the next request ID, skipping `kInvalidReqId` on wrap-around.
ReqId GenNextReqId(std::atomic<ReqId::ValueType>& next_req_id) {
  ReqId::ValueType id = next_req_id.fetch_add(1, std::memory_order_relaxed) + 1;
  if (id == kInvalidReqId.value()) {
    id = next_req_id.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  return ReqId(id);
}

// Returns true if no device allowlist is set or the device name is permitted.
bool IsDeviceAllowed(absl::Span<const std::string> allowed_devices,
                     std::string_view name) {
  return allowed_devices.empty() ||
         (!name.empty() &&
          std::find(allowed_devices.begin(), allowed_devices.end(), name) !=
              allowed_devices.end());
}

// Copies allowed NICs from the discovered inventory into empty host fields.
void ApplyNicInventory(const Config& config, const nic::NicInventory& inv,
                       HostInfo& self) {
  if (self.tcp_nics.empty()) {
    for (const nic::TcpNic& nic : inv.GetTcpNics()) {
      if (IsDeviceAllowed(config.allowed_devices, nic.if_name)) {
        self.tcp_nics.push_back(nic);
      }
    }
  }
  if (self.rdma_nics.empty()) {
    for (const nic::RdmaNic& nic : inv.GetRdmaNics()) {
      if (IsDeviceAllowed(config.allowed_devices, nic.ib_dev_name) ||
          IsDeviceAllowed(config.allowed_devices, nic.netdev_name)) {
        self.rdma_nics.push_back(nic);
      }
    }
  }
}

// Populates missing local NIC topology from cached or loopback discovery.
void PopulateNicInventory(const Config& config, HostInfo& self) {
  if (!self.tcp_nics.empty() && !self.rdma_nics.empty()) return;
  if (self.control_plane_listener.GetIpAddr().IsLoopback()) {
    const nic::NicInventory inv =
        nic::NicInventory::Discover(/*allow_loopback=*/true);
    ApplyNicInventory(config, inv, self);
  } else {
    ApplyNicInventory(config, nic::NicInventory::Instance(), self);
  }
}

}  // namespace

bool Engine::Item::IsValid() const {
  return !requests.empty() &&
         std::all_of(requests.begin(), requests.end(),
                     [](const Request& r) { return r.IsValid(); });
}

std::unique_ptr<Engine> Engine::Create(
    const Config& config, HostInfo& self,
    GetPeerHostInfoFn get_peer_host_info_fn,
    RecvPostCallback recv_post_callback,
    ResolveAddrCallback resolve_addr_callback) {
  if (ABSL_PREDICT_FALSE(!config.IsValid())) {
    LOG(ERROR) << "invalid config";
    return nullptr;
  }
  if (ABSL_PREDICT_FALSE(config.require_dataplane_encryption)) {
    LOG(ERROR) << "dataplane encryption is not supported";
    return nullptr;
  }
  if (ABSL_PREDICT_FALSE(config.transport_type == TransportType::kRdma)) {
    LOG(ERROR) << "RDMA transport is not supported";
    return nullptr;
  }
  if (ABSL_PREDICT_FALSE(get_peer_host_info_fn == nullptr)) {
    LOG(ERROR) << "null peer host info lookup";
    return nullptr;
  }

  PopulateNicInventory(config, self);

  auto engine =
      absl::WrapUnique(new Engine(config, self, std::move(recv_post_callback),
                                  std::move(resolve_addr_callback)));
  std::unique_ptr<ChannelManager> channel_manager =
      ChannelManager::Create(config, self, engine->metrics_);
  if (ABSL_PREDICT_FALSE(channel_manager == nullptr)) {
    LOG(ERROR) << "failed to create channel manager";
    return nullptr;
  }

  engine->transfer_manager_ = TransferManager::Create(
      config, self, engine->tracker_, engine->metrics_, engine->tracer_,
      std::move(get_peer_host_info_fn), std::move(channel_manager));
  if (ABSL_PREDICT_FALSE(engine->transfer_manager_ == nullptr)) {
    LOG(ERROR) << "failed to create transfer manager";
    return nullptr;
  }
  engine->transfer_manager_->Start();
  return engine;
}

Engine::Engine(const Config& config, const HostInfo& self,
               RecvPostCallback recv_post_callback,
               ResolveAddrCallback resolve_addr_callback)
    : config_(config),
      self_(self),
      next_req_id_(RandomStart<ReqId::ValueType>()),
      tracer_(TraceConfig{.sample_every_n = 0}),
      tracker_(
          metrics_, tracer_, std::move(recv_post_callback),
          std::move(resolve_addr_callback),
          [this](const PeerId& peer,
                 std::shared_ptr<PostTracker::PostState> state,
                 std::vector<Request> reply_reqs,
                 std::vector<RequestInfo> reply_infos) {
            const Handle handle = state->handle;
            transfer_manager_->Submit(peer,
                                      Post{
                                          .handle = handle,
                                          .requests = std::move(reply_reqs),
                                      },
                                      std::move(reply_infos), std::move(state),
                                      /*send_post_info=*/false);
          }) {}

absl::StatusOr<Handle> Engine::Enqueue(const PeerId& peer, Item item) {
  if (ABSL_PREDICT_FALSE(!peer.HasNonzeroIpPort())) {
    return absl::InvalidArgumentError("invalid peer endpoint");
  }
  if (ABSL_PREDICT_FALSE(item.requests.size() > PostInfoHeader::kMaxRequests)) {
    return absl::InvalidArgumentError("post exceeds max request count");
  }
  if (ABSL_PREDICT_FALSE(!item.IsValid())) {
    return absl::InvalidArgumentError("invalid post item");
  }

  const Op op = item.requests[0].op;
  if (ABSL_PREDICT_FALSE(op != Op::kWrite && op != Op::kRead)) {
    return absl::UnimplementedError("unsupported request op");
  }
  const bool is_write = op == Op::kWrite;

  std::vector<RequestInfo> req_infos;
  req_infos.reserve(item.requests.size());
  for (const Request& req : item.requests) {
    if (ABSL_PREDICT_FALSE(req.op != op)) {
      return absl::InvalidArgumentError("mixed ops in a single post");
    }
    const uint64_t nchunks = (req.len - 1) / kChunkSize + 1;
    if (ABSL_PREDICT_FALSE(nchunks > RequestInfo::kMaxChunksPerReq)) {
      return absl::InvalidArgumentError("request exceeds max chunk count");
    }
    req_infos.push_back(RequestInfo{
        .reqid = GenNextReqId(next_req_id_),
        .nchunks = static_cast<uint32_t>(nchunks),
        .raddr = addr_t(0),
        .total_len = req.len,
        .op = req.op,
        .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
        .metadata = req.metadata,
    });
  }

  const uint64_t start_mono_us =
      item.start_mono_us != 0 ? item.start_mono_us : util::MonoNowUs();
  absl::StatusOr<std::shared_ptr<PostTracker::PostState>> state =
      tracker_.AddInitiator(peer, item.requests, req_infos,
                            std::move(item.on_complete), start_mono_us,
                            item.trace_ctx);
  if (ABSL_PREDICT_FALSE(!state.ok())) {
    return state.status();
  }
  const Handle handle = (*state)->handle;

  auto& op_metrics = is_write ? metrics_.write : metrics_.read;
  for (const Request& req : item.requests) {
    op_metrics.request_size_bytes.Record(req.len);
  }
  tracer_.RecordEngineEnqueued(item.trace_ctx, handle, start_mono_us,
                               item.requests.size(), op);

  transfer_manager_->Submit(peer,
                            Post{
                                .handle = handle,
                                .requests = std::vector<Request>(
                                    item.requests.begin(), item.requests.end()),
                                .metadata = item.metadata,
                                .trace_ctx = item.trace_ctx,
                            },
                            std::move(req_infos), std::move(*state));
  return handle;
}

absl::StatusOr<Status> Engine::QueryUpdate(const Handle handle) {
  return tracker_.Poll(handle);
}

absl::Status Engine::RegisterMemory(void* addr, size_t length) {
  return absl::OkStatus();
}

absl::Status Engine::UnregisterMemory(const void* addr) {
  return absl::OkStatus();
}

std::string Engine::ExportChromeTraceJson() const {
  static_assert(
      ::peregrine::assumptions::kRulesToFollowWhenAddingNewTraceEvents);
  static_assert(assumptions::kLocalIdentityIsReadOnlyAfterControlPlaneStarts);
  return ChromeTraceExporter::Export(tracer_.Buffer().Snapshot(),
                                     self_.control_plane_listener.ToString());
}

}  // namespace peregrine::internal::engine2
