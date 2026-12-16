#ifndef PEREGRINE_SRC_INTERNAL_TRANSPORT_IMPL_H_
#define PEREGRINE_SRC_INTERNAL_TRANSPORT_IMPL_H_

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

#include "absl/functional/any_invocable.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport.h"
#include "peregrine/src/api/transport_metrics.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/control/control.h"
#include "peregrine/src/internal/engine/engine.h"
#include "peregrine/src/internal/engine_old/engine.h"

namespace peregrine::internal {

// This lightweight class implements the transport API. It delegates all the
// heavy work to its `engine`. In other words, this class serves as a thin
// adapter between the transport API and the engine, so the latter has more
// freedom to change.
// It is thread-safe.
class TransportImpl final : public Transport {
 public:
  // Returns true iff `config` should use the new engine (`engine2::Engine`).
  // Defaults to true unless the `PEREGRINE_ENGINE_OLD` environment variable is
  // enabled. Built-in RDMA always stays on `engine_old` because the new engine
  // does not support RDMA yet.
  static bool ShouldUseEngine2(const Config& config);

  // Creates a transport with the given `config` and control `endpoint`.
  static std::unique_ptr<TransportImpl> Create(
      const Config& config, const Endpoint& endpoint, SecurityCredentials creds,
      RecvPostCallback recv_post_callback = nullptr,
      ResolveAddrCallback resolve_addr_callback = nullptr);

  // Returns the (gRPC) control-plane endpoint of this transport instance.
  std::string GetControlEndpoint() const override {
    return self_.control_plane_listener.ToString();
  }

  // Posts a batch of transport `requests` to communicate with the `peer`.
  //
  // On success, returns a process-level unique `handle`, which can be used to
  // poll the request batch status. Returns an error on failure.
  //
  // If a non-null `on_complete` is provided, it is invoked once when the batch
  // of requests completes (either successfully or with an error), and the
  // `handle` is automatically removed. Callers providing `on_complete` do not
  // need to call `Poll()`.
  //
  // The caller must maintain the validity of the local/remote memory buffers
  // specified by the `request` until processing is complete.
  absl::StatusOr<Handle> Post(
      std::string_view peer, absl::Span<const Request> requests,
      absl::AnyInvocable<void(Status)> on_complete = nullptr,
      const Metadata& metadata = {}) override;

  // Polls the status of the transport request identified by the `handle`.
  //
  // If the `handle` is not found, returns an error. Otherwise, returns the
  // request status and automatically removes the `handle` if processing is
  // complete.
  //
  // Callers providing a non-null `on_complete` callback to `Post()` must not
  // call this `Poll()` function.
  absl::StatusOr<Status> Poll(Handle handle) override {
    return engine2_ ? engine2_->QueryUpdate(handle)
                    : engine_->QueryUpdate(handle);
  }

  // Registers a contiguous memory buffer of `length` bytes at the base `addr`.
  //
  // Pins the memory buffer in physical address space for RDMA access.
  // Returns OK on success, or an error status otherwise.
  absl::Status RegisterMemory(void* addr, size_t length) override {
    return engine2_ ? engine2_->RegisterMemory(addr, length)
                    : engine_->Helper()->RegisterMemory(addr, length);
  }

  // Unregisters the previously registered memory buffer at the base `addr`.
  //
  // Unpins the memory buffer from physical address space.
  // Returns OK on success, or an error status otherwise.
  absl::Status UnregisterMemory(const void* addr) override {
    return engine2_ ? engine2_->UnregisterMemory(addr)
                    : engine_->Helper()->UnregisterMemory(addr);
  }

  // Returns a snapshot of metrics.
  TransportMetrics GetTransportMetrics() const override;

  // Dynamically updates the trace configuration.
  void ConfigureTrace(const TraceConfig& config) override {
    engine2_ ? engine2_->ConfigureTrace(config)
             : engine_->Helper()->ConfigureTrace(config);
  }

  // Clears all buffered Post() trace records.
  void ClearTrace() override {
    engine2_ ? engine2_->ClearTrace() : engine_->Helper()->ClearTrace();
  }

  // Exports buffered Post() trace records in Chrome Trace Event JSON format.
  std::string ExportChromeTraceJson() const override {
    return engine2_ ? engine2_->ExportChromeTraceJson()
                    : engine_->Helper()->ExportChromeTraceJson();
  }

 private:
  // Constructor.
  explicit TransportImpl(const Config& config) : config_(config) {}

 private:
  const Config config_;
  HostInfo self_;
  std::unique_ptr<Control> control_;
  std::unique_ptr<Engine> engine_;
  // Used instead of `engine_` when `ShouldUseEngine2()` is true. Declared after
  // `control_`, whose `GetPeerHostInfo()` and `InvalidatePeerHostInfo()` it
  // invokes, so it is destroyed first.
  std::unique_ptr<engine2::Engine> engine2_;
};

}  // namespace peregrine::internal

#endif  // PEREGRINE_SRC_INTERNAL_TRANSPORT_IMPL_H_
