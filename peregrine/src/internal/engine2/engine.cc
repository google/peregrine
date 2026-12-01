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
#include "absl/strings/str_cat.h"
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
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/post.h"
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

// Returns the next handle, skipping `kInvalidHandle` on wrap-around.
Handle GenNextHandle(std::atomic<Handle::ValueType>& next_handle) {
  Handle::ValueType h = next_handle.fetch_add(1, std::memory_order_relaxed) + 1;
  if (h == kInvalidHandle.value()) {
    h = next_handle.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  return Handle(h);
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
      config, self, engine->outgoing_, engine->incoming_, engine->metrics_,
      engine->tracer_, std::move(get_peer_host_info_fn),
      std::move(channel_manager));
  if (ABSL_PREDICT_FALSE(engine->transfer_manager_ == nullptr)) {
    LOG(ERROR) << "failed to create transfer manager";
    return nullptr;
  }
  return engine;
}

Engine::Engine(const Config& config, const HostInfo& self,
               RecvPostCallback recv_post_callback,
               ResolveAddrCallback resolve_addr_callback)
    : config_(config),
      self_(self),
      next_handle_(RandomStart<Handle::ValueType>()),
      next_req_id_(RandomStart<ReqId::ValueType>()),
      tracer_(TraceConfig{.sample_every_n = 0}),
      outgoing_(metrics_, tracer_),
      incoming_(metrics_, tracer_, std::move(recv_post_callback),
                std::move(resolve_addr_callback),
                [this](const Endpoint& peer, Handle handle,
                       absl::Span<const RequestInfo> reqs) {
                  onRecvRead(peer, handle, reqs);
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
    // For local reads, register the local destination buffer in the incoming
    // tracker; cleared to 0 below so no memory addresses go on the wire.
    const addr_t local_dst =
        is_write ? addr_t(0)
                 : addr_t(reinterpret_cast<uintptr_t>(req.laddr));
    req_infos.push_back(RequestInfo{
        .reqid = GenNextReqId(next_req_id_),
        .nchunks = static_cast<uint32_t>(nchunks),
        .raddr = local_dst,
        .total_len = req.len,
        .op = req.op,
        .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
        .metadata = req.metadata,
    });
  }

  const uint64_t start_mono_us =
      item.start_mono_us != 0 ? item.start_mono_us : util::MonoNowUs();
  RequestTracker& tracker = is_write ? outgoing_ : incoming_;

  constexpr int kMaxHandleAttempts = 16;
  Handle handle = kInvalidHandle;
  bool added_handle = false;
  for (int attempt = 0; attempt < kMaxHandleAttempts; ++attempt) {
    handle = GenNextHandle(next_handle_);
    if (tracker.Add(handle, start_mono_us, std::move(item.on_complete),
                    item.trace_ctx)) {
      added_handle = true;
      break;
    }
  }
  if (ABSL_PREDICT_FALSE(!added_handle)) {
    return absl::ResourceExhaustedError("failed to register handle");
  }
  if (ABSL_PREDICT_FALSE(
          !tracker.AddInitiatorReqs(handle, req_infos, peer))) {
    tracker.Remove(handle);
    return absl::InternalError("failed to register requests for handle");
  }

  // Clear local destination addresses now that the incoming tracker has
  // recorded them so raw memory addresses are not sent on the wire.
  if (!is_write) {
    for (RequestInfo& info : req_infos) info.raddr = addr_t(0);
  }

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
                            std::move(req_infos));
  return handle;
}

void Engine::onRecvRead(const PeerId& peer, const Handle handle,
                        const absl::Span<const RequestInfo> reqs) {
  for (const RequestInfo& req : reqs) {
    const uint64_t expected_chunks = (req.total_len - 1) / kChunkSize + 1;
    if (ABSL_PREDICT_FALSE(req.nchunks != expected_chunks)) {
      LOG(WARNING) << "read request chunk count mismatch for " << handle
                   << ": got " << req.nchunks << ", expected "
                   << expected_chunks;
      incoming_.Remove(handle, peer);
      return;
    }
  }
  // TODO: Key outgoing read replies by {peer, handle} so remote handles cannot
  // collide with locally initiated handles.
  if (ABSL_PREDICT_FALSE(
          !outgoing_.Add(
              handle, /*start_mono_us=*/0,
              [this, peer, handle](const Status status) {
                if (status == Status::kSuccess) {
                  if (incoming_.OnReqComplete(handle, peer)) {
                    incoming_.Remove(handle, peer);
                  }
                } else {
                  incoming_.Remove(handle, peer);
                }
              },
              TraceContext{}))) {
    LOG(WARNING) << "read reply handle already exists in outgoing tracker: "
                 << handle;
    incoming_.Remove(handle, peer);
    return;
  }

  // Convert resolved read descriptors into a data-only write reply; the
  // initiator already registered its local destination buffers.
  std::vector<Request> write_reqs;
  std::vector<RequestInfo> req_infos;
  write_reqs.reserve(reqs.size());
  req_infos.reserve(reqs.size());
  for (const RequestInfo& req : reqs) {
    write_reqs.push_back(Request{
        .op = Op::kWrite,
        .laddr = reinterpret_cast<Byte*>(req.raddr.value()),
        .raddr = nullptr,
        .len = req.total_len,
        .metadata = req.metadata,
    });
    RequestInfo info = req;
    info.op = Op::kWrite;
    info.raddr = addr_t(0);
    req_infos.push_back(info);
  }

  if (ABSL_PREDICT_FALSE(
          !outgoing_.AddInitiatorReqs(handle, req_infos, peer))) {
    LOG(WARNING) << "failed to register read reply requests for " << handle;
    outgoing_.Remove(handle);
    incoming_.Remove(handle, peer);
    return;
  }

  transfer_manager_->Submit(peer,
                            Post{
                                .handle = handle,
                                .requests = std::move(write_reqs),
                            },
                            std::move(req_infos), /*send_post_info=*/false);
}

absl::StatusOr<Status> Engine::QueryUpdate(const Handle handle) {
  for (RequestTracker* tracker : {&outgoing_, &incoming_}) {
    const Status s = tracker->Check(handle);
    if (IsInProgress(s)) return s;
    if (IsCompleted(s)) {
      tracker->Remove(handle);
      return s;
    }
  }
  return absl::NotFoundError(absl::StrCat("unknown handle ", handle.value()));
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
