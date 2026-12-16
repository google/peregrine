#include <stdlib.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport.h"
#include "peregrine/src/api/transport_metrics.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/api/transport_util.h"
#include "peregrine/src/internal/transport_impl.h"
#include "peregrine/src/util/app.h"
#include "peregrine/src/util/macro.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::internal::testing {
namespace {

using ::absl_testing::IsOk;
using ::testing::Combine;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Ne;
using ::testing::Not;
using ::testing::Pointwise;
using ::testing::TestParamInfo;
using ::testing::Values;

constexpr char kEngineOldEnvVar[] = "PEREGRINE_ENGINE_OLD";

// Sets or unsets an environment variable for the lifetime of this object,
// restoring its previous value on destruction.
class ScopedEnvVar {
 public:
  ScopedEnvVar(const char* name, const char* value) : name_(name) {
    if (const char* old = ::getenv(name_.c_str()); old != nullptr) {
      old_value_ = old;
    }
    if (value != nullptr) {
      ::setenv(name_.c_str(), value, /*overwrite=*/1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  DISALLOW_COPY(ScopedEnvVar);
  DISALLOW_MOVE(ScopedEnvVar);
  ~ScopedEnvVar() {
    if (old_value_.has_value()) {
      ::setenv(name_.c_str(), old_value_->c_str(), /*overwrite=*/1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

 private:
  std::string name_;
  std::optional<std::string> old_value_;
};

using Param = std::tuple</*buf_size=*/size_t, /*num_conns_per_peer=*/int,
                         /*use_engine2=*/bool>;

std::string ToString(const TestParamInfo<Param>& info) {
  const size_t size = std::get<0>(info.param);
  const int nconns = std::get<1>(info.param);
  const bool use_engine2 = std::get<2>(info.param);
  return absl::StrFormat("BufSize_%zu_NumConnsPerPeer_%d_%s", size, nconns,
                         use_engine2 ? "Engine2" : "Engine1");
}

class TransportImplTest : public ::testing::TestWithParam<Param> {
 protected:
  TransportImplTest()
      : engine_env_(kEngineOldEnvVar, std::get<2>(GetParam()) ? "0" : "1"),
        size_(std::get<0>(GetParam())),
        size1_(std::max(1UL, size_ / 2)),
        size2_(size_ - size1_),
        nconns_(std::get<1>(GetParam())),
        a_(size_, nconns_, /*recv_post_callback=*/nullptr,
           [this](const Metadata&,
                  const Metadata& req_meta) -> absl::Span<Byte> {
             uint64_t offset = 0;
             std::memcpy(&offset, req_meta.data(), sizeof(offset));
             if (offset > a_.DataSize()) {
               return {};
             }
             return absl::MakeSpan(a_.DataPtr() + offset,
                                   a_.DataSize() - offset);
           }),
        b_(size_, nconns_, /*recv_post_callback=*/nullptr,
           [this](const Metadata&,
                  const Metadata& req_meta) -> absl::Span<Byte> {
             uint64_t offset = 0;
             std::memcpy(&offset, req_meta.data(), sizeof(offset));
             if (offset > b_.DataSize()) {
               return {};
             }
             return absl::MakeSpan(b_.DataPtr() + offset,
                                   b_.DataSize() - offset);
           }) {
    DCHECK_EQ(a_.DataSize(), b_.DataSize());
  }

  std::vector<Request> MakeRequests(const Op op) {
    const auto pa = a_.DataPtr();
    const auto pb = b_.DataPtr();
    std::vector<Request> reqs;
    if (size2_ <= 0) {
      Metadata meta{};
      uint64_t offset = 0;
      std::memcpy(meta.data(), &offset, sizeof(offset));
      reqs.push_back({op, pa, pb, size_, /*rkey=*/0, meta});
    } else {
      Metadata meta1{};
      uint64_t offset1 = 0;
      std::memcpy(meta1.data(), &offset1, sizeof(offset1));
      reqs.push_back({op, pa, pb, size1_, /*rkey=*/0, meta1});

      Metadata meta2{};
      uint64_t offset2 = size1_;
      std::memcpy(meta2.data(), &offset2, sizeof(offset2));
      reqs.push_back({op, pa + size1_, pb + size1_, size2_, /*rkey=*/0, meta2});
    }
    return reqs;
  }

  static std::string Info(const Request& req, const Handle h, const Status s) {
    return absl::StrFormat("%s handle = 0x%x, status = %s @ thread #%s",
                           ToString(req.op), h.value(), ToString(s),
                           util::ThreadId());
  }

  void WaitForCompletion(Transport& t, const Handle h,
                         absl::Span<const Request> reqs) {
    while (true) {
      const absl::StatusOr<Status> s = t.Poll(h);
      ASSERT_TRUE(s.ok()) << s.status();
      for (const auto& req : reqs) {
        LOG(INFO) << Info(req, h, *s);
      }
      if (IsCompleted(*s)) break;
      absl::SleepFor(absl::Seconds(1));
    }
  }

 protected:
  // Must be initialized before `a_` and `b_` so their transports observe the
  // parameterized engine selection.
  ScopedEnvVar engine_env_;
  const size_t size_;
  const size_t size1_;
  const size_t size2_;
  const int nconns_;
  util::App a_;
  util::App b_;
};

INSTANTIATE_TEST_SUITE_P(, TransportImplTest,
                         Combine(/*buf_size=*/Values(1, 65536, 1048575),
                                 /*num_conns_per_peer=*/Values(1, 8, 16),
                                 /*use_engine2=*/Values(false, true)),
                         ToString);

TEST_P(TransportImplTest, Read) {
  // Pre-condition: no single byte at A is equal to B.
  a_.ClearData();
  b_.GenData();
  ASSERT_THAT(a_.Data(), Pointwise(Ne(), b_.Data()));

  // Use one thread to emulate a local process.
  util::Thread a([this]() {
    Transport& at = a_.GetTransport();
    const Transport& bt = b_.GetTransport();
    const std::string peer = bt.GetControlEndpoint();
    Metadata meta{};
    uint64_t offset = 0;
    std::memcpy(meta.data(), &offset, sizeof(offset));
    const Request req = {
        .op = Op::kRead,
        .laddr = a_.DataPtr(),
        .raddr = b_.DataPtr(),
        .len = a_.DataSize(),
        .rkey = 0,
        .metadata = meta,
    };
    const std::vector<Request> reqs = {req};
    const absl::StatusOr<Handle> h = at.Post(peer, reqs);
    ASSERT_TRUE(h.ok()) << h.status();
    WaitForCompletion(at, *h, reqs);
  });

  // Use another thread to emulate a remote process.
  util::Thread b([]() { /* no code is needed. */ });

  absl::SleepFor(absl::Seconds(1));
  a.join();
  b.join();

  // Post-condition: all the bytes at A are equal to B.
  EXPECT_THAT(a_.Data(), Pointwise(Eq(), b_.Data()));
}

TEST_P(TransportImplTest, Write) {
  // Pre-condition: no single byte at B is equal to A.
  a_.GenData();
  b_.ClearData();
  ASSERT_THAT(b_.Data(), Pointwise(Ne(), a_.Data()));

  // Use one thread to emulate a local process.
  util::Thread a([this]() {
    Transport& at = a_.GetTransport();
    const Transport& bt = b_.GetTransport();
    const std::string peer = bt.GetControlEndpoint();
    const std::vector<Request> reqs = MakeRequests(Op::kWrite);
    const absl::StatusOr<Handle> h = at.Post(peer, reqs);
    ASSERT_TRUE(h.ok()) << h.status();
    WaitForCompletion(at, *h, reqs);
  });

  // Use another thread to emulate a remote process.
  util::Thread b([]() { /* no code is needed. */ });

  a.join();
  b.join();

  // Post-condition: all the bytes at B are equal to A.
  EXPECT_THAT(b_.Data(), Pointwise(Eq(), a_.Data()));
}

TEST(TransportImplEngineSelectionTest, UnsetAndDisabledDefaultToEngine2) {
  for (const char* val :
       {static_cast<const char*>(nullptr), "", "0", "false", "no", "off"}) {
    ScopedEnvVar env(kEngineOldEnvVar, val);
    EXPECT_TRUE(TransportImpl::ShouldUseEngine2(
        {.transport_type = TransportType::kAny}))
        << (val ? val : "<unset>");
    EXPECT_TRUE(TransportImpl::ShouldUseEngine2(
        {.transport_type = TransportType::kTcp}))
        << (val ? val : "<unset>");
    EXPECT_FALSE(TransportImpl::ShouldUseEngine2(
        {.transport_type = TransportType::kRdma}))
        << (val ? val : "<unset>");
  }
}

TEST(TransportImplEngineSelectionTest, EnabledSelectsEngineOldForAllTypes) {
  for (const char* val : {"1", "true", "TRUE", "yes", "on"}) {
    ScopedEnvVar env(kEngineOldEnvVar, val);
    for (const TransportType type :
         {TransportType::kAny, TransportType::kTcp, TransportType::kRdma}) {
      EXPECT_FALSE(TransportImpl::ShouldUseEngine2({.transport_type = type}))
          << val;
    }
  }
}

TEST(TransportImplEngineSelectionTest, BuiltInRdmaFallsBackToEngineOld) {
  ScopedEnvVar env(kEngineOldEnvVar, "0");
  EXPECT_FALSE(TransportImpl::ShouldUseEngine2(
      {.transport_type = TransportType::kRdma}));
}

TEST(TransportImplEngine2Test, WriteWithCallbackMetricsTraceAndMemoryReg) {
  ScopedEnvVar env(kEngineOldEnvVar, nullptr);
  constexpr size_t kBufSize = 64 * 1024;
  constexpr Metadata kPostMeta = {1, 2, 3};
  constexpr Metadata kReqMeta = {4, 5, 6};

  absl::Notification recv_done;
  Status recv_status = Status::kNotFound;
  Metadata got_post_meta = {};
  util::App sender(kBufSize, /*num_conns_per_peer=*/2);
  util::App receiver(
      kBufSize, /*num_conns_per_peer=*/2,
      [&](Status s, const Metadata& post_meta,
          absl::Span<const Metadata> /*req_metas*/) {
        recv_status = s;
        got_post_meta = post_meta;
        recv_done.Notify();
      },
      [&](const Metadata& post_meta,
          const Metadata& req_meta) -> absl::Span<Byte> {
        if (post_meta != kPostMeta || req_meta != kReqMeta) return {};
        return absl::MakeSpan(receiver.DataPtr(), receiver.DataSize());
      });

  sender.GenData();
  receiver.ClearData();
  Transport& st = sender.GetTransport();
  Transport& rt = receiver.GetTransport();
  st.ConfigureTrace(TraceConfig{.sample_every_n = 1});

  EXPECT_THAT(st.RegisterMemory(sender.DataPtr(), sender.DataSize()), IsOk());
  EXPECT_THAT(rt.RegisterMemory(receiver.DataPtr(), receiver.DataSize()),
              IsOk());

  absl::Notification send_done;
  Status send_status = Status::kNotFound;
  const std::array<Request, 1> reqs = {Request{
      .op = Op::kWrite,
      .laddr = sender.DataPtr(),
      .raddr = nullptr,
      .len = sender.DataSize(),
      .metadata = kReqMeta,
  }};
  const absl::StatusOr<Handle> handle =
      st.Post(rt.GetControlEndpoint(), reqs,
              [&](Status s) {
                send_status = s;
                send_done.Notify();
              },
              kPostMeta);
  ASSERT_THAT(handle, IsOk());

  ASSERT_TRUE(send_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  ASSERT_TRUE(recv_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(send_status, Status::kSuccess);
  EXPECT_EQ(recv_status, Status::kSuccess);
  EXPECT_EQ(got_post_meta, kPostMeta);
  EXPECT_THAT(receiver.Data(), Pointwise(Eq(), sender.Data()));

  const TransportMetrics sm = st.GetTransportMetrics();
  const TransportMetrics rm = rt.GetTransportMetrics();
  EXPECT_EQ(sm.write.bytes, kBufSize);
  EXPECT_EQ(sm.write.errors, 0);
  EXPECT_EQ(sm.write.e2e_latency_us.Count(), 1);
  EXPECT_EQ(sm.write.request_size_bytes.Count(), 1);
  EXPECT_EQ(rm.recv_post_latency_us.Count(), 1);
  EXPECT_GE(rm.rpc_requests_received, 1);

  const std::string json = st.ExportChromeTraceJson();
  EXPECT_THAT(json, HasSubstr("\"traceEvents\""));
  EXPECT_THAT(json, HasSubstr("TransportImpl::Post("));
  EXPECT_THAT(json, HasSubstr("SendChunk("));
  EXPECT_THAT(json, HasSubstr("kAllRequestsDone"));
  st.ClearTrace();
  EXPECT_THAT(st.ExportChromeTraceJson(),
              Not(HasSubstr("TransportImpl::Post(")));

  EXPECT_THAT(st.UnregisterMemory(sender.DataPtr()), IsOk());
  EXPECT_THAT(rt.UnregisterMemory(receiver.DataPtr()), IsOk());
}

TEST(TransportImplEngine2Test, ReconnectsAfterPeerRestartsOnNewDataPlanePort) {
  ScopedEnvVar env(kEngineOldEnvVar, nullptr);
  constexpr size_t kBufSize = 32 * 1024;
  constexpr Metadata kMeta = {7, 8, 9};

  util::App sender(kBufSize, /*num_conns_per_peer=*/2);
  sender.GenData();
  Transport& st = sender.GetTransport();

  std::string peer_endpoint;
  {
    std::vector<Byte> rx_buf1(kBufSize, 0);
    util::App receiver1(
        kBufSize, /*num_conns_per_peer=*/2, /*recv_post_callback=*/nullptr,
        [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
          return absl::MakeSpan(rx_buf1);
        });
    peer_endpoint = receiver1.GetTransport().GetControlEndpoint();

    absl::Notification done1;
    Status status1 = Status::kNotFound;
    const std::array<Request, 1> reqs = {Request{
        .op = Op::kWrite,
        .laddr = sender.DataPtr(),
        .raddr = nullptr,
        .len = sender.DataSize(),
        .metadata = kMeta,
    }};
    ASSERT_THAT(st.Post(peer_endpoint, reqs,
                        [&](Status s) {
                          status1 = s;
                          done1.Notify();
                        }),
                IsOk());
    ASSERT_TRUE(done1.WaitForNotificationWithTimeout(absl::Seconds(10)));
    ASSERT_EQ(status1, Status::kSuccess);
    EXPECT_THAT(rx_buf1, Pointwise(Eq(), sender.Data()));
  }

  // Recreate the receiver on the exact same control-plane endpoint, binding new
  // ephemeral data-plane ports. After teardown evicts the stale cached host
  // info, the sender must re-fetch host info and complete writes cleanly.
  std::vector<Byte> rx_buf2(kBufSize, 0);
  std::unique_ptr<Transport> receiver2 = CreateTransport(
      peer_endpoint,
      {.transport_type = TransportType::kTcp,
       .num_parallel_connections = 2,
       .resolve_addr_callback =
           [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
         return absl::MakeSpan(rx_buf2);
       }});
  ASSERT_NE(receiver2, nullptr);

  sender.GenData();
  const std::array<Request, 1> reqs2 = {Request{
      .op = Op::kWrite,
      .laddr = sender.DataPtr(),
      .raddr = nullptr,
      .len = sender.DataSize(),
      .metadata = kMeta,
  }};
  Status final_status = Status::kFailure;
  // A first post immediately after restart may race ahead of peer-disconnect
  // detection on the old sockets and fail; the subsequent retry must observe
  // the invalidated cache and succeed against the restarted peer.
  for (int attempt = 0; attempt < 5; ++attempt) {
    absl::Notification done2;
    Status attempt_status = Status::kNotFound;
    ASSERT_THAT(st.Post(peer_endpoint, reqs2,
                        [&](Status s) {
                          attempt_status = s;
                          done2.Notify();
                        }),
                IsOk());
    ASSERT_TRUE(done2.WaitForNotificationWithTimeout(absl::Seconds(10)));
    final_status = attempt_status;
    if (final_status == Status::kSuccess) break;
    absl::SleepFor(absl::Milliseconds(50));
  }
  EXPECT_EQ(final_status, Status::kSuccess);
  EXPECT_THAT(rx_buf2, Pointwise(Eq(), sender.Data()));
  EXPECT_GE(receiver2->GetTransportMetrics().rpc_requests_received, 1);
}

}  // namespace
}  // namespace peregrine::internal::testing
