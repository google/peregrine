#include "peregrine/src/internal/transport_impl.h"

#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

#include "absl/base/optimization.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_metrics.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/assumptions.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/control/control.h"
#include "peregrine/src/internal/engine/engine.h"
#include "peregrine/src/internal/engine_old/engine.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/clock.h"
#include "peregrine/src/util/envvar.h"

namespace peregrine::internal {

namespace {
constexpr char kEngine2EnvVar[] = "PEREGRINE_ENGINE2";
}  // namespace

bool TransportImpl::ShouldUseEngine2(const Config& config) {
  if (!util::IsEnvVarEnabled(kEngine2EnvVar)) return false;
  if (config.transport_type == TransportType::kRdma) {
    LOG(WARNING) << kEngine2EnvVar
                 << " is enabled, but RDMA is not supported in engine2; "
                    "falling back to engine1";
    return false;
  }
  return true;
}

std::unique_ptr<TransportImpl> TransportImpl::Create(
    const Config& config, const Endpoint& endpoint, SecurityCredentials creds,
    RecvPostCallback recv_post_callback,
    ResolveAddrCallback resolve_addr_callback) {
  if ABSL_PREDICT_FALSE (!config.IsValid()) {
    LOG(ERROR) << "invalid config";
    return nullptr;
  }
  if ABSL_PREDICT_FALSE (endpoint.HasZeroIpAddr()) {
    LOG(ERROR) << "invalid control-plane endpoint " << endpoint;
    return nullptr;
  }
  if ABSL_PREDICT_FALSE (!creds.IsValid()) {
    LOG(ERROR) << "invalid security credentials";
    return nullptr;
  }

  // Set host info and then create control plane.
  auto t = absl::WrapUnique(new TransportImpl(config));
  t->self_.control_plane_listener = endpoint;
  t->self_.data_plane_listeners = {};
  t->control_ = Control::Create(t->config_, t->self_, creds);
  if ABSL_PREDICT_FALSE (t->control_ == nullptr) {
    LOG(ERROR) << "failed to create control plane for " << t->self_;
    return nullptr;
  }

  // Create data plane, which will populate host info.
  if (ShouldUseEngine2(t->config_)) {
    LOG(INFO) << "using engine2";
    Control* const control = t->control_.get();
    t->engine2_ = engine2::Engine::Create(
        t->config_, t->self_,
        [control](const Endpoint& peer) {
          return control->GetPeerHostInfo(peer);
        },
        std::move(recv_post_callback), std::move(resolve_addr_callback),
        [control](const Endpoint& peer) {
          control->InvalidatePeerHostInfo(peer);
        });
  } else {
    t->engine_old_ = EngineOld::Create(t->config_, t->self_, *t->control_,
                                       std::move(recv_post_callback),
                                       std::move(resolve_addr_callback));
  }
  if ABSL_PREDICT_FALSE (t->engine_old_ == nullptr && t->engine2_ == nullptr) {
    LOG(ERROR) << "failed to create data plane for " << t->self_;
    return nullptr;
  }

  // Start serving control-plane RPCs once data-plane listeners are populated.
  if ABSL_PREDICT_FALSE (!t->control_->Start()) {
    LOG(ERROR) << "failed to start control plane for " << t->self_;
    return nullptr;
  }
  DCHECK(t->self_.IsValid());
  return t;
}

absl::StatusOr<Handle> TransportImpl::Post(
    std::string_view peer, absl::Span<const Request> requests,
    absl::AnyInvocable<void(Status)> on_complete, const Metadata& metadata) {
  const uint64_t start_mono_us = util::MonoNowUs();
  const TraceContext trace_ctx =
      engine2_ ? engine2_->Tracer().MaybeStartTrace()
               : engine_old_->Helper()->Tracer().MaybeStartTrace();
  const Endpoint endpoint = Endpoint::Create(peer);
  if ABSL_PREDICT_FALSE (!endpoint.HasNonzeroIpPort()) {
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid peer endpoint ", peer));
  }

  if (requests.empty()) {
    return absl::InvalidArgumentError("Empty requests");
  }

  absl::flat_hash_set<Op> ops;
  for (const auto& request : requests) {
    if ABSL_PREDICT_FALSE (!request.IsValid()) {
      return absl::InvalidArgumentError(
          absl::StrCat("Invalid ", request.ToString()));
    }
    ops.insert(request.op);
  }

  // TODO(yongx): support mixed op types.
  if (ops.size() > 1) {
    return absl::InvalidArgumentError(
        "All requests must have the same op type");
  }

  if (engine2_ != nullptr) {
    return engine2_->Enqueue(endpoint, {requests, std::move(on_complete),
                                        metadata, start_mono_us, trace_ctx});
  }
  return engine_old_->Enqueue(endpoint, {requests, std::move(on_complete),
                                         metadata, start_mono_us, trace_ctx});
}

TransportMetrics TransportImpl::GetTransportMetrics() const {
  static_assert(assumptions::kRulesToFollowWhenAddingNewMetrics);
  TransportMetrics m;
  control_->GetMetrics(m);
  engine2_ ? engine2_->GetMetrics(m) : engine_old_->GetMetrics(m);
  return m;
}

}  // namespace peregrine::internal
