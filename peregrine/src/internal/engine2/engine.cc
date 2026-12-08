#include "peregrine/src/internal/engine2/engine.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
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
#include "peregrine/src/internal/engine2/peer_discovery.h"
#include "peregrine/src/internal/engine2/poll_table.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/post_tracker.h"
#include "peregrine/src/internal/engine2/transfer_manager.h"
#include "peregrine/src/internal/trace/chrome_trace_exporter.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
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
  Handle::ValueType id =
      next_handle.fetch_add(1, std::memory_order_relaxed) + 1;
  if (ABSL_PREDICT_FALSE(id == kInvalidHandle.value())) {
    id = next_handle.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  return Handle(id);
}

// Wraps `cb` to record callback completion when tracing is enabled.
PostTracker::OnDone WrapCallback(TraceRecorder& tracer, const Handle handle,
                                 const TraceContext& trace_ctx,
                                 PostTracker::OnDone cb) {
  if (ABSL_PREDICT_TRUE(!trace_ctx.is_traced)) {
    return cb;
  }
  return [&tracer, handle, trace_ctx,
          cb = std::move(cb)](const Status status) mutable {
    std::move(cb)(status);
    if (status == Status::kSuccess) {
      tracer.RecordCallbackDone(trace_ctx, handle, /*worker_id=*/0);
    }
  };
}

// Returns the next request ID, skipping `kInvalidReqId` on wrap-around.
ReqId GenNextReqId(std::atomic<ReqId::ValueType>& next_req_id) {
  ReqId::ValueType id = next_req_id.fetch_add(1, std::memory_order_relaxed) + 1;
  if (id == kInvalidReqId.value()) {
    id = next_req_id.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  return ReqId(id);
}

}  // namespace

bool Engine::Item::IsValid() const { return ::peregrine::IsValid(requests); }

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

  self.PopulateNicInventory(config.allowed_devices);

  auto engine =
      absl::WrapUnique(new Engine(config, self, std::move(recv_post_callback),
                                  std::move(resolve_addr_callback)));
  engine->transfer_manager_ = TransferManager::Create(
      config, self, engine->tracker_, engine->metrics_, engine->tracer_,
      std::move(get_peer_host_info_fn));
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
      poll_table_(tracer_),
      tracker_(metrics_, tracer_, std::move(recv_post_callback),
               std::move(resolve_addr_callback)) {}

absl::StatusOr<Handle> Engine::Enqueue(const PeerId& peer, Item item) {
  if (ABSL_PREDICT_FALSE(!peer.HasNonzeroIpPort())) {
    return absl::InvalidArgumentError("invalid peer endpoint");
  }
  if (ABSL_PREDICT_FALSE(item.requests.empty() ||
                         item.requests.size() > PostInfoHeader::kMaxRequests)) {
    return absl::InvalidArgumentError("invalid request count");
  }

  const Op op = item.requests[0].op;
  if (ABSL_PREDICT_FALSE(op != Op::kWrite && op != Op::kRead)) {
    return absl::UnimplementedError("unsupported request op");
  }

  // Validate requests and build wire descriptors in a single pass.
  std::vector<RequestInfo> req_infos;
  req_infos.reserve(item.requests.size());
  for (const Request& req : item.requests) {
    if (ABSL_PREDICT_FALSE(!req.IsValid())) {
      return absl::InvalidArgumentError("invalid post item");
    }
    if (ABSL_PREDICT_FALSE(req.op != op)) {
      return absl::InvalidArgumentError("mixed ops in a single post");
    }
    const uint64_t nchunks = ChunkCount(req.len);
    if (ABSL_PREDICT_FALSE(nchunks > RequestInfo::kMaxChunksPerReq)) {
      return absl::InvalidArgumentError("request exceeds max chunk count");
    }
    req_infos.push_back(RequestInfo{
        .reqid = GenNextReqId(next_req_id_),
        .nchunks = static_cast<uint32_t>(nchunks),
        .raddr = addr_t(0),
        .total_len = req.len,
        .op = op,
        .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
        .metadata = req.metadata,
    });
  }

  const uint64_t start_mono_us =
      item.start_mono_us != 0 ? item.start_mono_us : util::MonoNowUs();
  auto registered = registerPost(peer, item, req_infos, start_mono_us);
  if (ABSL_PREDICT_FALSE(!registered.ok())) return registered.status();
  auto [handle, state] = std::move(*registered);

  auto& op_metrics = op == Op::kWrite ? metrics_.write : metrics_.read;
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
                            std::move(req_infos), std::move(state));
  return handle;
}

absl::StatusOr<std::pair<Handle, std::shared_ptr<PostTracker::PostState>>>
Engine::registerPost(const PeerId& peer, Item& item,
                     const absl::Span<const RequestInfo> req_infos,
                     const uint64_t start_mono_us) {
  constexpr int kMaxHandleAttempts = 16;
  const bool is_polled = (item.on_complete == nullptr);
  for (int i = 0; i < kMaxHandleAttempts; ++i) {
    const Handle handle = GenNextHandle(next_handle_);
    if (is_polled &&
        ABSL_PREDICT_FALSE(!poll_table_.Register(handle, item.trace_ctx))) {
      continue;
    }
    absl::StatusOr<std::shared_ptr<PostTracker::PostState>> state =
        tracker_.AddInitiator(handle, peer, item.requests, req_infos,
                              /*on_complete=*/nullptr, start_mono_us,
                              item.trace_ctx);
    if (ABSL_PREDICT_TRUE(state.ok())) {
      // Attach completion callback while `state` keeps ~PostState() deferred.
      if (is_polled) {
        (*state)->SetOnDone([this, handle](const Status status) {
          poll_table_.Complete(handle, status);
        });
      } else {
        (*state)->SetOnDone(WrapCallback(tracer_, handle, item.trace_ctx,
                                         std::move(item.on_complete)));
      }
      return std::make_pair(handle, std::move(*state));
    }
    // Roll back the poll entry registered above before retrying or failing.
    if (is_polled) poll_table_.Erase(handle);
    if (!absl::IsAlreadyExists(state.status())) return state.status();
  }
  return absl::ResourceExhaustedError("failed to allocate unique handle");
}

absl::StatusOr<Status> Engine::QueryUpdate(const Handle handle) {
  return poll_table_.Poll(handle);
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
