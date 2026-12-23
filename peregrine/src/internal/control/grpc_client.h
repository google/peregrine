#ifndef PEREGRINE_SRC_INTERNAL_CONTROL_GRPC_CLIENT_H_
#define PEREGRINE_SRC_INTERNAL_CONTROL_GRPC_CLIENT_H_

#include <memory>

#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "grpcpp/security/credentials.h"
#include "peregrine/src/internal/assumptions.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/control/message.pb.h"
#include "peregrine/src/internal/control/service.grpc.pb.h"
#include "peregrine/src/util/macro.h"

namespace peregrine::internal {

// gRPC client wrapper for sending control requests to a peer gRPC server.
// It is thread-safe.
class GrpcClient final {
  static_assert(assumptions::kThereIsOnlyOnePairOfWrapperControlMessages);

 public:
  // Default per-RPC timeout so unreachable peers cannot stall callers
  // indefinitely.
  static constexpr absl::Duration kDefaultTimeout = absl::Seconds(5);

  // Constructor binding to a peer endpoint (e.g. "127.0.0.1:50051")
  // using explicit gRPC channel credentials.
  GrpcClient(const Endpoint& peer,
             std::shared_ptr<grpc::ChannelCredentials> creds);

  // Disallows copy/move operations.
  DISALLOW_COPY(GrpcClient);
  DISALLOW_MOVE(GrpcClient);

  // Destructor.
  ~GrpcClient() = default;

  // Synchronously sends a unary request to the peer, failing with
  // `DeadlineExceeded` if no response arrives within the timeout.
  absl::StatusOr<proto::RespMsg> SendUnary(
      const proto::ReqMsg& request,
      absl::Duration timeout = kDefaultTimeout) const;

 private:
  // Returns true if the invariant holds.
  bool invariant() const { return stub_ != nullptr; }

 private:
  std::unique_ptr<control::PeregrineService::Stub> stub_;
};

}  // namespace peregrine::internal

#endif  // PEREGRINE_SRC_INTERNAL_CONTROL_GRPC_CLIENT_H_
