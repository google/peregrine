#include "peregrine/src/internal/engine/engine.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_metrics.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine/peer_discovery.h"
#include "peregrine/src/internal/engine/post.h"

namespace peregrine::internal::testing {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::NotNull;

GetPeerHostInfoFn StaticPeerLookup() {
  return [](const PeerId& peer) -> absl::StatusOr<HostInfo> {
    HostInfo info;
    info.control_plane_listener = peer;
    return info;
  };
}

class EngineTest : public ::testing::Test {
 protected:
  EngineTest() {
    self_.control_plane_listener = Endpoint::Create("127.0.0.1:10000");
  }

  std::unique_ptr<Engine> CreateEngine(
      GetPeerHostInfoFn lookup = StaticPeerLookup()) {
    return Engine::Create(Config{}, self_, std::move(lookup));
  }

  HostInfo self_;
  std::array<Byte, 64> buf_ = {};
};

TEST_F(EngineTest, ItemValidity) {
  const Request valid = {.op = Op::kWrite, .laddr = buf_.data(), .len = 64};
  const Request no_buffer = {.op = Op::kWrite, .laddr = nullptr, .len = 64};
  const Request empty_buffer = {.op = Op::kWrite, .laddr = buf_.data()};

  EXPECT_FALSE(Engine::Item{}.IsValid());

  const std::vector<Request> ok = {valid, valid};
  EXPECT_TRUE(Engine::Item{.requests = ok}.IsValid());

  const std::vector<Request> bad_addr = {valid, no_buffer};
  EXPECT_FALSE(Engine::Item{.requests = bad_addr}.IsValid());

  const std::vector<Request> bad_len = {empty_buffer};
  EXPECT_FALSE(Engine::Item{.requests = bad_len}.IsValid());
}

TEST_F(EngineTest, CreateRejectsInvalidConfigAndEncryption) {
  Config bad_conns;
  bad_conns.num_conns_per_peer = 0;
  EXPECT_EQ(Engine::Create(bad_conns, self_, StaticPeerLookup()), nullptr);

  Config encrypted;
  encrypted.require_dataplane_encryption = true;
  EXPECT_EQ(Engine::Create(encrypted, self_, StaticPeerLookup()), nullptr);

  Config rdma;
  rdma.transport_type = TransportType::kRdma;
  EXPECT_EQ(Engine::Create(rdma, self_, StaticPeerLookup()), nullptr);

  EXPECT_EQ(Engine::Create(Config{}, self_, /*get_peer_host_info_fn=*/nullptr),
            nullptr);
}

TEST_F(EngineTest, EnqueueRejectsMixedOpsAndInvalidInputs) {
  const std::unique_ptr<Engine> engine = CreateEngine();
  ASSERT_THAT(engine, NotNull());

  const Endpoint peer = Endpoint::Create("127.0.0.1:20000");
  const std::vector<Request> mixed_reqs = {
      {.op = Op::kWrite, .laddr = buf_.data(), .len = buf_.size()},
      {.op = Op::kRead, .laddr = buf_.data(), .len = buf_.size()},
  };
  EXPECT_THAT(engine->Enqueue(peer, Engine::Item{.requests = mixed_reqs}),
              StatusIs(absl::StatusCode::kInvalidArgument));

  const std::vector<Request> write_req = {
      {.op = Op::kWrite, .laddr = buf_.data(), .len = buf_.size()}};
  EXPECT_THAT(engine->Enqueue(Endpoint(), Engine::Item{.requests = write_req}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(engine->Enqueue(peer, Engine::Item{}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  const absl::Span<const Request> oversized(write_req.data(),
                                            PostInfoHeader::kMaxRequests + 1);
  EXPECT_THAT(engine->Enqueue(peer, Engine::Item{.requests = oversized}),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(EngineTest, ReadSetupFailureRecordsReadError) {
  auto engine = CreateEngine([](const PeerId&) -> absl::StatusOr<HostInfo> {
    return absl::UnavailableError("unreachable");
  });
  ASSERT_THAT(engine, NotNull());

  absl::Notification done;
  Status final_status = Status::kInProgress;
  const std::vector<Request> reqs = {
      {.op = Op::kRead, .laddr = buf_.data(), .len = buf_.size()}};
  ASSERT_THAT(engine->Enqueue(Endpoint::Create("127.0.0.1:20002"),
                              Engine::Item{
                                  .requests = reqs,
                                  .on_complete = [&](Status s) {
                                    final_status = s;
                                    done.Notify();
                                  },
                              }),
              IsOk());
  ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(final_status, Status::kFailure);

  TransportMetrics metrics;
  engine->GetMetrics(metrics);
  EXPECT_EQ(metrics.read.request_size_bytes.Count(), 1);
  EXPECT_EQ(metrics.read.errors, 1);
  EXPECT_EQ(metrics.write.errors, 0);
}

TEST_F(EngineTest, EnqueueReturnsUniqueHandlesAndTracksStatus) {
  // Keep lookup blocked until test ends so handles stay in progress.
  absl::Notification release;
  auto engine = CreateEngine([&](const PeerId&) -> absl::StatusOr<HostInfo> {
    release.WaitForNotification();
    return absl::UnavailableError("shutdown");
  });
  ASSERT_THAT(engine, NotNull());

  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf_.data(), .len = buf_.size()}};
  const Endpoint peer = Endpoint::Create("127.0.0.1:20000");
  absl::flat_hash_set<Handle> handles;
  for (int i = 0; i < 10; ++i) {
    const absl::StatusOr<Handle> h =
        engine->Enqueue(peer, Engine::Item{.requests = reqs});
    ASSERT_THAT(h, IsOk());
    EXPECT_NE(*h, kInvalidHandle);
    EXPECT_TRUE(handles.insert(*h).second);
    EXPECT_THAT(engine->QueryUpdate(*h), IsOkAndHolds(Status::kInProgress));
  }
  EXPECT_THAT(engine->QueryUpdate(Handle(0)),
              StatusIs(absl::StatusCode::kNotFound));
  release.Notify();
}

TEST_F(EngineTest, SetupFailureInvokesOnCompleteWithFailure) {
  auto engine = CreateEngine([](const PeerId&) -> absl::StatusOr<HostInfo> {
    return absl::UnavailableError("unreachable");
  });
  ASSERT_THAT(engine, NotNull());

  absl::Notification done;
  Status final_status = Status::kInProgress;
  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf_.data(), .len = buf_.size()}};
  const absl::StatusOr<Handle> h = engine->Enqueue(
      Endpoint::Create("127.0.0.1:20000"), Engine::Item{
                                               .requests = reqs,
                                               .on_complete = [&](Status s) {
                                                 final_status = s;
                                                 done.Notify();
                                               },
                                           });
  ASSERT_THAT(h, IsOk());
  ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(final_status, Status::kFailure);
}

TEST_F(EngineTest, SetupFailureReportedByQueryUpdateForPolledPost) {
  auto engine = CreateEngine([](const PeerId&) -> absl::StatusOr<HostInfo> {
    return absl::UnavailableError("unreachable");
  });
  ASSERT_THAT(engine, NotNull());

  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf_.data(), .len = buf_.size()}};
  const absl::StatusOr<Handle> h = engine->Enqueue(
      Endpoint::Create("127.0.0.1:20001"), Engine::Item{.requests = reqs});
  ASSERT_THAT(h, IsOk());

  absl::StatusOr<Status> status = Status::kInProgress;
  const absl::Time deadline = absl::Now() + absl::Seconds(10);
  while (absl::Now() < deadline) {
    status = engine->QueryUpdate(*h);
    if (!status.ok() || *status != Status::kInProgress) break;
    absl::SleepFor(absl::Milliseconds(5));
  }
  EXPECT_THAT(status, IsOkAndHolds(Status::kFailure));
  // Reaped once observed by QueryUpdate.
  EXPECT_THAT(engine->QueryUpdate(*h), StatusIs(absl::StatusCode::kNotFound));

  TransportMetrics metrics;
  engine->GetMetrics(metrics);
  EXPECT_EQ(metrics.write.request_size_bytes.Count(), 1);
  EXPECT_EQ(metrics.write.errors, 1);
}

TEST_F(EngineTest, MemoryRegistrationAndMetrics) {
  const std::unique_ptr<Engine> engine = CreateEngine();
  ASSERT_THAT(engine, NotNull());

  EXPECT_THAT(engine->RegisterMemory(buf_.data(), buf_.size()), IsOk());
  EXPECT_THAT(engine->UnregisterMemory(buf_.data()), IsOk());

  TransportMetrics metrics;
  engine->GetMetrics(metrics);
  engine->ConfigureTrace(TraceConfig{.sample_every_n = 1});
  engine->ClearTrace();
  EXPECT_THAT(engine->ExportChromeTraceJson(), Not(IsEmpty()));
}

TEST_F(EngineTest, CreatePopulatesNicInventoryAndPreservesCallerTopology) {
  Config cfg;
  cfg.allowed_devices = {"lo"};
  const std::unique_ptr<Engine> engine =
      Engine::Create(cfg, self_, StaticPeerLookup());
  ASSERT_THAT(engine, NotNull());
  ASSERT_EQ(self_.tcp_nics.size(), 1);
  EXPECT_EQ(self_.tcp_nics[0].if_name, "lo");
  EXPECT_EQ(self_.tcp_nics[0].pci.numa_node, -1);
  EXPECT_THAT(self_.rdma_nics, IsEmpty());

  HostInfo custom;
  custom.control_plane_listener = Endpoint::Create("127.0.0.1:10001");
  custom.tcp_nics = {{.rail_id = 7, .pci = {.numa_node = -1}, .if_name = "lo"}};
  const std::unique_ptr<Engine> custom_engine =
      Engine::Create(cfg, custom, StaticPeerLookup());
  ASSERT_THAT(custom_engine, NotNull());
  ASSERT_EQ(custom.tcp_nics.size(), 1);
  EXPECT_EQ(custom.tcp_nics[0].rail_id, 7u);
  EXPECT_EQ(custom.tcp_nics[0].if_name, "lo");
}

// Helper owning two loopback `Engine` instances and their `HostInfo`s.
struct LoopbackPair {
  HostInfo host_a;
  HostInfo host_b;
  std::unique_ptr<Engine> engine_a;
  std::unique_ptr<Engine> engine_b;

  void Init(int num_conns, RecvPostCallback recv_b = nullptr,
            ResolveAddrCallback resolve_b = nullptr,
            ResolveAddrCallback resolve_a = nullptr) {
    Config cfg;
    cfg.num_conns_per_peer = num_conns;
    cfg.allowed_devices = {"lo"};
    host_a.control_plane_listener = Endpoint::Create("127.0.0.1:30001");
    host_b.control_plane_listener = Endpoint::Create("127.0.0.1:30002");

    auto lookup_a = [this](const PeerId& p) -> absl::StatusOr<HostInfo> {
      if (p == host_b.control_plane_listener) return host_b;
      return absl::NotFoundError("unknown peer");
    };
    auto lookup_b = [this](const PeerId& p) -> absl::StatusOr<HostInfo> {
      if (p == host_a.control_plane_listener) return host_a;
      return absl::NotFoundError("unknown peer");
    };
    engine_a =
        Engine::Create(cfg, host_a, std::move(lookup_a),
                       /*recv_post_callback=*/nullptr, std::move(resolve_a));
    engine_b = Engine::Create(cfg, host_b, std::move(lookup_b),
                              std::move(recv_b), std::move(resolve_b));
    ASSERT_THAT(engine_a, NotNull());
    ASSERT_THAT(engine_b, NotNull());
  }
};

TEST(EngineEndToEndTest, SingleWriteCallbackAndPolling) {
  std::vector<Byte> src1(4096);
  for (size_t i = 0; i < src1.size(); ++i) src1[i] = static_cast<Byte>(i + 1);
  std::vector<Byte> dst1(src1.size(), 0);
  std::vector<Byte> src2(4096, 0xCC);
  std::vector<Byte> dst2(src2.size(), 0);

  LoopbackPair pair;
  pair.Init(/*num_conns=*/2, /*recv_b=*/nullptr,
            [&](const Metadata&, const Metadata& req_meta) -> absl::Span<Byte> {
              if (req_meta[0] == 1) return absl::MakeSpan(dst1);
              if (req_meta[0] == 2) return absl::MakeSpan(dst2);
              return {};
            });

  // 1. Callback completion.
  absl::Notification done1;
  Status status1 = Status::kInProgress;
  Metadata meta1 = {};
  meta1[0] = 1;
  const std::vector<Request> reqs1 = {{.op = Op::kWrite,
                                       .laddr = src1.data(),
                                       .raddr = dst1.data(),
                                       .len = src1.size(),
                                       .metadata = meta1}};
  ASSERT_THAT(pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                                     Engine::Item{
                                         .requests = reqs1,
                                         .on_complete = [&](Status s) {
                                           status1 = s;
                                           done1.Notify();
                                         },
                                     }),
              IsOk());
  ASSERT_TRUE(done1.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(status1, Status::kSuccess);
  EXPECT_EQ(dst1, src1);

  // 2. Polling completion via QueryUpdate.
  Metadata meta2 = {};
  meta2[0] = 2;
  const std::vector<Request> reqs2 = {{.op = Op::kWrite,
                                       .laddr = src2.data(),
                                       .raddr = dst2.data(),
                                       .len = src2.size(),
                                       .metadata = meta2}};
  const absl::StatusOr<Handle> h2 = pair.engine_a->Enqueue(
      pair.host_b.control_plane_listener, Engine::Item{.requests = reqs2});
  ASSERT_THAT(h2, IsOk());

  absl::StatusOr<Status> polled = Status::kInProgress;
  const absl::Time deadline = absl::Now() + absl::Seconds(10);
  while (absl::Now() < deadline) {
    polled = pair.engine_a->QueryUpdate(*h2);
    if (!polled.ok() || *polled != Status::kInProgress) break;
    absl::SleepFor(absl::Milliseconds(2));
  }
  EXPECT_THAT(polled, IsOkAndHolds(Status::kSuccess));
  EXPECT_EQ(dst2, src2);
  EXPECT_THAT(pair.engine_a->QueryUpdate(*h2),
              StatusIs(absl::StatusCode::kNotFound));

  TransportMetrics metrics;
  pair.engine_a->GetMetrics(metrics);
  EXPECT_EQ(metrics.write.bytes, src1.size() + src2.size());
  EXPECT_EQ(metrics.write.request_size_bytes.Count(), 2);
  EXPECT_EQ(metrics.write.e2e_latency_us.Count(), 2);
  EXPECT_EQ(metrics.write.errors, 0);
}

TEST(EngineEndToEndTest, MultiRequestMultiChunkOverParallelConnections) {
  const size_t len1 = kChunkSize * 3 + 123;
  const size_t len2 = kChunkSize * 2 + 456;
  std::vector<Byte> src1(len1);
  std::vector<Byte> src2(len2);
  for (size_t i = 0; i < len1; ++i) src1[i] = static_cast<Byte>((i * 7) & 0xff);
  for (size_t i = 0; i < len2; ++i)
    src2[i] = static_cast<Byte>((i * 13 + 5) & 0xff);
  std::vector<Byte> dst1(len1, 0);
  std::vector<Byte> dst2(len2, 0);

  LoopbackPair pair;
  pair.Init(/*num_conns=*/4, /*recv_b=*/nullptr,
            [&](const Metadata&, const Metadata& req_meta) -> absl::Span<Byte> {
              if (req_meta[0] == 1) return absl::MakeSpan(dst1);
              if (req_meta[0] == 2) return absl::MakeSpan(dst2);
              return {};
            });

  absl::Notification done;
  Status final_status = Status::kInProgress;
  Metadata meta1 = {};
  meta1[0] = 1;
  Metadata meta2 = {};
  meta2[0] = 2;
  const std::vector<Request> reqs = {
      {.op = Op::kWrite,
       .laddr = src1.data(),
       .raddr = dst1.data(),
       .len = len1,
       .metadata = meta1},
      {.op = Op::kWrite,
       .laddr = src2.data(),
       .raddr = dst2.data(),
       .len = len2,
       .metadata = meta2},
  };
  ASSERT_THAT(pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                                     Engine::Item{
                                         .requests = reqs,
                                         .on_complete = [&](Status s) {
                                           final_status = s;
                                           done.Notify();
                                         },
                                     }),
              IsOk());
  ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(final_status, Status::kSuccess);
  EXPECT_EQ(dst1, src1);
  EXPECT_EQ(dst2, src2);
}

TEST(EngineEndToEndTest, BidirectionalConcurrentWrites) {
  const size_t len = kChunkSize + 512;
  std::vector<Byte> src_ab(len, 0x11);
  std::vector<Byte> dst_ab(len, 0);
  std::vector<Byte> src_ba(len, 0x22);
  std::vector<Byte> dst_ba(len, 0);

  LoopbackPair pair;
  pair.Init(/*num_conns=*/2, /*recv_b=*/nullptr,
            [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
              return absl::MakeSpan(dst_ab);
            },
            [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
              return absl::MakeSpan(dst_ba);
            });

  absl::Notification done_ab;
  absl::Notification done_ba;
  Status status_ab = Status::kInProgress;
  Status status_ba = Status::kInProgress;

  const std::vector<Request> req_ab = {{.op = Op::kWrite,
                                        .laddr = src_ab.data(),
                                        .raddr = dst_ab.data(),
                                        .len = len}};
  const std::vector<Request> req_ba = {{.op = Op::kWrite,
                                        .laddr = src_ba.data(),
                                        .raddr = dst_ba.data(),
                                        .len = len}};

  ASSERT_THAT(pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                                     Engine::Item{
                                         .requests = req_ab,
                                         .on_complete = [&](Status s) {
                                           status_ab = s;
                                           done_ab.Notify();
                                         },
                                     }),
              IsOk());
  ASSERT_THAT(pair.engine_b->Enqueue(pair.host_a.control_plane_listener,
                                     Engine::Item{
                                         .requests = req_ba,
                                         .on_complete = [&](Status s) {
                                           status_ba = s;
                                           done_ba.Notify();
                                         },
                                     }),
              IsOk());

  ASSERT_TRUE(done_ab.WaitForNotificationWithTimeout(absl::Seconds(10)));
  ASSERT_TRUE(done_ba.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(status_ab, Status::kSuccess);
  EXPECT_EQ(status_ba, Status::kSuccess);
  EXPECT_EQ(dst_ab, src_ab);
  EXPECT_EQ(dst_ba, src_ba);
}

TEST(EngineEndToEndTest, ResolveAddrAndRecvPostCallbacks) {
  std::vector<Byte> src(8192, 0x7E);
  std::vector<Byte> dst(src.size(), 0);
  Metadata expected_post_meta = {};
  expected_post_meta[0] = 0xAA;
  Metadata expected_req_meta = {};
  expected_req_meta[0] = 0xBB;

  absl::Notification recv_done;
  Status recv_status = Status::kInProgress;
  Metadata got_post_meta = {};
  Metadata got_req_meta = {};

  LoopbackPair pair;
  pair.Init(
      /*num_conns=*/2,
      /*recv_b=*/
      [&](Status s, const Metadata& post_meta,
          absl::Span<const Metadata> req_metas) {
        recv_status = s;
        got_post_meta = post_meta;
        if (!req_metas.empty()) got_req_meta = req_metas[0];
        recv_done.Notify();
      },
      /*resolve_b=*/
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(dst);
      });

  absl::Notification send_done;
  Status send_status = Status::kInProgress;
  const std::vector<Request> reqs = {{.op = Op::kWrite,
                                      .laddr = src.data(),
                                      .raddr = nullptr,
                                      .len = src.size(),
                                      .metadata = expected_req_meta}};
  ASSERT_THAT(pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                                     Engine::Item{
                                         .requests = reqs,
                                         .on_complete = [&](Status s) {
                                           send_status = s;
                                           send_done.Notify();
                                         },
                                         .metadata = expected_post_meta,
                                     }),
              IsOk());

  ASSERT_TRUE(send_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  ASSERT_TRUE(recv_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(send_status, Status::kSuccess);
  EXPECT_EQ(recv_status, Status::kSuccess);
  EXPECT_EQ(got_post_meta, expected_post_meta);
  EXPECT_EQ(got_req_meta, expected_req_meta);
  EXPECT_EQ(dst, src);
}

TEST(EngineEndToEndTest, TracedTransfersExportChromeTraceAndUntracedIsEmpty) {
  std::vector<Byte> src1(kChunkSize + 256, 0x3A);
  std::vector<Byte> dst1(src1.size(), 0);
  std::vector<Byte> src2(1024, 0x7B);
  std::vector<Byte> dst2(src2.size(), 0);

  LoopbackPair pair;
  pair.Init(/*num_conns=*/2, /*recv_b=*/nullptr,
            [&](const Metadata&, const Metadata& req_meta) -> absl::Span<Byte> {
              if (req_meta[0] == 1) return absl::MakeSpan(dst1);
              if (req_meta[0] == 2) return absl::MakeSpan(dst2);
              return {};
            });

  // 1. Cold-start traced write with callback exports full lifecycle JSON.
  pair.engine_a->ConfigureTrace(TraceConfig{.sample_every_n = 1});
  absl::Notification done1;
  Status status1 = Status::kInProgress;
  Metadata meta1 = {};
  meta1[0] = 1;
  const std::vector<Request> reqs1 = {{.op = Op::kWrite,
                                       .laddr = src1.data(),
                                       .raddr = dst1.data(),
                                       .len = src1.size(),
                                       .metadata = meta1}};
  ASSERT_THAT(pair.engine_a->Enqueue(
                  pair.host_b.control_plane_listener,
                  Engine::Item{
                      .requests = reqs1,
                      .on_complete = [&](Status s) {
                        status1 = s;
                        done1.Notify();
                      },
                      .trace_ctx = pair.engine_a->Tracer().MaybeStartTrace(),
                  }),
              IsOk());
  ASSERT_TRUE(done1.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(status1, Status::kSuccess);
  EXPECT_EQ(dst1, src1);

  // Callback completion trace is recorded right after `on_complete` returns.
  std::string json;
  const absl::Time trace_deadline = absl::Now() + absl::Seconds(5);
  while (absl::Now() < trace_deadline) {
    json = pair.engine_a->ExportChromeTraceJson();
    if (absl::StrContains(json, "[kCallbackDone]")) break;
    absl::SleepFor(absl::Milliseconds(2));
  }
  EXPECT_THAT(json, HasSubstr("TransportImpl::Post("));
  EXPECT_THAT(json, HasSubstr("Engine::createSendWorkers [Cold-Start]"));
  EXPECT_THAT(json, HasSubstr("Engine::processWrite("));
  EXPECT_THAT(json, HasSubstr("SendChunk("));
  EXPECT_THAT(json, HasSubstr("RecvChunk("));
  EXPECT_THAT(json, HasSubstr("ChunkTracker::Acquire"));
  EXPECT_THAT(json, HasSubstr("Channel::Read(Payload -> DstAddr)"));
  EXPECT_THAT(json, HasSubstr("RecvAck & Update("));
  EXPECT_THAT(json, HasSubstr("kRequestDone"));
  EXPECT_THAT(json, HasSubstr("kAllRequestsDone"));
  EXPECT_THAT(json, HasSubstr("[kCallbackDone]"));

  // 2. Warm polled traced write exports kPollReaped without cold-start setup.
  pair.engine_a->ClearTrace();
  Metadata meta2 = {};
  meta2[0] = 2;
  const std::vector<Request> reqs2 = {{.op = Op::kWrite,
                                       .laddr = src2.data(),
                                       .raddr = dst2.data(),
                                       .len = src2.size(),
                                       .metadata = meta2}};
  const absl::StatusOr<Handle> h2 = pair.engine_a->Enqueue(
      pair.host_b.control_plane_listener,
      Engine::Item{
          .requests = reqs2,
          .trace_ctx = pair.engine_a->Tracer().MaybeStartTrace(),
      });
  ASSERT_THAT(h2, IsOk());
  absl::StatusOr<Status> polled = Status::kInProgress;
  const absl::Time poll_deadline = absl::Now() + absl::Seconds(10);
  while (absl::Now() < poll_deadline) {
    polled = pair.engine_a->QueryUpdate(*h2);
    if (!polled.ok() || *polled != Status::kInProgress) break;
    absl::SleepFor(absl::Milliseconds(2));
  }
  EXPECT_THAT(polled, IsOkAndHolds(Status::kSuccess));
  const std::string warm_json = pair.engine_a->ExportChromeTraceJson();
  EXPECT_THAT(warm_json, HasSubstr("[kPollReaped]"));
  EXPECT_THAT(warm_json, Not(HasSubstr("[Cold-Start]")));

  // 3. Untraced transfer records no trace events.
  pair.engine_a->ClearTrace();
  pair.engine_a->ConfigureTrace(TraceConfig{.sample_every_n = 0});
  absl::Notification done3;
  ASSERT_THAT(pair.engine_a->Enqueue(
                  pair.host_b.control_plane_listener,
                  Engine::Item{
                      .requests = reqs2,
                      .on_complete = [&](Status) { done3.Notify(); },
                      .trace_ctx = pair.engine_a->Tracer().MaybeStartTrace(),
                  }),
              IsOk());
  ASSERT_TRUE(done3.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_THAT(pair.engine_a->Tracer().Buffer().Snapshot(), IsEmpty());
}

TEST(EngineEndToEndTest, ReadMultiRequestMultiChunkCallbackAndPolled) {
  std::vector<Byte> src1(2 * kChunkSize + 137);
  std::vector<Byte> src2(kChunkSize + 53);
  for (size_t i = 0; i < src1.size(); ++i) {
    src1[i] = static_cast<Byte>((i * 31 + 7) & 0xFF);
  }
  for (size_t i = 0; i < src2.size(); ++i) {
    src2[i] = static_cast<Byte>((i * 17 + 3) & 0xFF);
  }
  std::vector<Byte> dst1(src1.size(), 0);
  std::vector<Byte> dst2(src2.size(), 0);

  Metadata post_meta = {7, 8, 9};
  Metadata req_meta1 = {1, 2, 3};
  Metadata req_meta2 = {4, 5, 6};

  absl::Notification recv1_done;
  Status recv1_status = Status::kInProgress;
  Metadata got_post_meta = {};
  std::vector<Metadata> got_req_metas;
  int recv_count = 0;
  absl::Notification recv2_done;

  LoopbackPair pair;
  pair.Init(
      /*num_conns=*/4,
      [&](Status status, const Metadata& pm, absl::Span<const Metadata> rms) {
        ++recv_count;
        if (recv_count == 1) {
          recv1_status = status;
          got_post_meta = pm;
          got_req_metas.assign(rms.begin(), rms.end());
          recv1_done.Notify();
        } else if (recv_count == 2) {
          recv2_done.Notify();
        }
      },
      [&](const Metadata&, const Metadata& rm) -> absl::Span<Byte> {
        if (rm == req_meta1) return absl::MakeSpan(src1);
        if (rm == req_meta2) return absl::MakeSpan(src2);
        return {};
      });

  // 1. Callback-mode multi-request multi-chunk read.
  absl::Notification read1_done;
  Status read1_status = Status::kInProgress;
  const std::vector<Request> reqs = {
      {.op = Op::kRead,
       .laddr = dst1.data(),
       .raddr = nullptr,
       .len = dst1.size(),
       .metadata = req_meta1},
      {.op = Op::kRead,
       .laddr = dst2.data(),
       .raddr = nullptr,
       .len = dst2.size(),
       .metadata = req_meta2},
  };
  ASSERT_THAT(pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                                     Engine::Item{
                                         .requests = reqs,
                                         .on_complete = [&](Status s) {
                                           read1_status = s;
                                           read1_done.Notify();
                                         },
                                         .metadata = post_meta,
                                     }),
              IsOk());

  ASSERT_TRUE(read1_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  ASSERT_TRUE(recv1_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(read1_status, Status::kSuccess);
  EXPECT_EQ(recv1_status, Status::kSuccess);
  EXPECT_EQ(got_post_meta, post_meta);
  EXPECT_THAT(got_req_metas,
              ::testing::UnorderedElementsAre(req_meta1, req_meta2));
  EXPECT_EQ(dst1, src1);
  EXPECT_EQ(dst2, src2);

  // 2. Polling-mode read reaped via QueryUpdate.
  std::fill(dst1.begin(), dst1.end(), 0);
  const std::vector<Request> polled_reqs = {
      {.op = Op::kRead,
       .laddr = dst1.data(),
       .raddr = nullptr,
       .len = dst1.size(),
       .metadata = req_meta1},
  };
  const absl::StatusOr<Handle> h2 =
      pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                             Engine::Item{.requests = polled_reqs});
  ASSERT_THAT(h2, IsOk());

  absl::StatusOr<Status> polled = Status::kInProgress;
  const absl::Time deadline = absl::Now() + absl::Seconds(10);
  while (absl::Now() < deadline) {
    polled = pair.engine_a->QueryUpdate(*h2);
    if (!polled.ok() || *polled != Status::kInProgress) break;
    absl::SleepFor(absl::Milliseconds(2));
  }
  EXPECT_THAT(polled, IsOkAndHolds(Status::kSuccess));
  EXPECT_THAT(pair.engine_a->QueryUpdate(*h2),
              StatusIs(absl::StatusCode::kNotFound));
  ASSERT_TRUE(recv2_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(dst1, src1);

  TransportMetrics metrics_a;
  TransportMetrics metrics_b;
  pair.engine_a->GetMetrics(metrics_a);
  pair.engine_b->GetMetrics(metrics_b);
  EXPECT_EQ(metrics_a.read.request_size_bytes.Count(), 3);
  EXPECT_EQ(metrics_a.read.e2e_latency_us.Count(), 2);
  EXPECT_EQ(metrics_a.read.errors, 0);
  EXPECT_EQ(metrics_a.recv_post_latency_us.Count(), 0);
  EXPECT_EQ(metrics_b.recv_post_latency_us.Count(), 0);
}

TEST(EngineEndToEndTest, ReadResolutionFailureNotifiesInitiatorAndResponder) {
  std::vector<Byte> dst(1024, 0);
  absl::Notification recv_done;
  Status recv_status = Status::kInProgress;

  LoopbackPair pair;
  pair.Init(
      /*num_conns=*/2,
      [&](Status status, const Metadata&, absl::Span<const Metadata>) {
        recv_status = status;
        recv_done.Notify();
      },
      [](const Metadata&, const Metadata&) -> absl::Span<Byte> { return {}; });

  absl::Notification read_done;
  Status read_status = Status::kInProgress;
  const std::vector<Request> reqs = {
      {.op = Op::kRead, .laddr = dst.data(), .len = dst.size()}};
  ASSERT_THAT(pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                                     Engine::Item{
                                         .requests = reqs,
                                         .on_complete = [&](Status s) {
                                           read_status = s;
                                           read_done.Notify();
                                         },
                                     }),
              IsOk());

  ASSERT_TRUE(read_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  ASSERT_TRUE(recv_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(read_status, Status::kFailure);
  EXPECT_EQ(recv_status, Status::kFailure);

  TransportMetrics metrics_a;
  pair.engine_a->GetMetrics(metrics_a);
  EXPECT_EQ(metrics_a.read.errors, 1);
}

TEST(EngineEndToEndTest, BidirectionalConcurrentReadsAndWrites) {
  const size_t len = kChunkSize + 321;
  std::vector<Byte> src_w_ab(len, 0x11);
  std::vector<Byte> dst_w_ab(len, 0);
  std::vector<Byte> src_r_b(len, 0x22);
  std::vector<Byte> dst_r_a(len, 0);
  std::vector<Byte> src_r_a(len, 0x33);
  std::vector<Byte> dst_r_b(len, 0);

  Metadata meta_w_ab = {1};
  Metadata meta_r_b = {2};
  Metadata meta_r_a = {3};

  absl::Notification done_w_ab;
  absl::Notification done_r_a;
  absl::Notification done_r_b;
  Status status_w_ab = Status::kInProgress;
  Status status_r_a = Status::kInProgress;
  Status status_r_b = Status::kInProgress;

  LoopbackPair pair;
  pair.Init(
      /*num_conns=*/2, /*recv_b=*/nullptr,
      /*resolve_b=*/
      [&](const Metadata&, const Metadata& rm) -> absl::Span<Byte> {
        if (rm == meta_w_ab) return absl::MakeSpan(dst_w_ab);
        if (rm == meta_r_b) return absl::MakeSpan(src_r_b);
        return {};
      },
      /*resolve_a=*/
      [&](const Metadata&, const Metadata& rm) -> absl::Span<Byte> {
        if (rm == meta_r_a) return absl::MakeSpan(src_r_a);
        return {};
      });

  const std::vector<Request> req_w_ab = {{.op = Op::kWrite,
                                          .laddr = src_w_ab.data(),
                                          .len = len,
                                          .metadata = meta_w_ab}};
  const std::vector<Request> req_r_a = {{.op = Op::kRead,
                                         .laddr = dst_r_a.data(),
                                         .len = len,
                                         .metadata = meta_r_b}};
  const std::vector<Request> req_r_b = {{.op = Op::kRead,
                                         .laddr = dst_r_b.data(),
                                         .len = len,
                                         .metadata = meta_r_a}};

  ASSERT_THAT(pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                                     Engine::Item{
                                         .requests = req_w_ab,
                                         .on_complete = [&](Status s) {
                                           status_w_ab = s;
                                           done_w_ab.Notify();
                                         },
                                     }),
              IsOk());
  ASSERT_THAT(pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                                     Engine::Item{
                                         .requests = req_r_a,
                                         .on_complete = [&](Status s) {
                                           status_r_a = s;
                                           done_r_a.Notify();
                                         },
                                     }),
              IsOk());
  ASSERT_THAT(pair.engine_b->Enqueue(pair.host_a.control_plane_listener,
                                     Engine::Item{
                                         .requests = req_r_b,
                                         .on_complete = [&](Status s) {
                                           status_r_b = s;
                                           done_r_b.Notify();
                                         },
                                     }),
              IsOk());

  ASSERT_TRUE(done_w_ab.WaitForNotificationWithTimeout(absl::Seconds(10)));
  ASSERT_TRUE(done_r_a.WaitForNotificationWithTimeout(absl::Seconds(10)));
  ASSERT_TRUE(done_r_b.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(status_w_ab, Status::kSuccess);
  EXPECT_EQ(status_r_a, Status::kSuccess);
  EXPECT_EQ(status_r_b, Status::kSuccess);
  EXPECT_EQ(dst_w_ab, src_w_ab);
  EXPECT_EQ(dst_r_a, src_r_b);
  EXPECT_EQ(dst_r_b, src_r_a);
}

TEST(EngineEndToEndTest,
     ReceiverShutdownAfterRecvCallbackStillDeliversAckToSender) {
  const size_t len = 2 * kChunkSize + 512;
  std::vector<Byte> src(len);
  for (size_t i = 0; i < len; ++i) src[i] = static_cast<Byte>((i * 29 + 3));
  std::vector<Byte> dst(len, 0);

  absl::Notification recv_done;
  Status recv_status = Status::kInProgress;

  LoopbackPair pair;
  pair.Init(
      /*num_conns=*/2,
      /*recv_b=*/
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_status = s;
        recv_done.Notify();
      },
      /*resolve_b=*/
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(dst);
      });

  absl::Notification send_done;
  Status send_status = Status::kInProgress;
  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = src.data(), .len = len}};
  ASSERT_THAT(pair.engine_a->Enqueue(pair.host_b.control_plane_listener,
                                     Engine::Item{
                                         .requests = reqs,
                                         .on_complete = [&](Status s) {
                                           send_status = s;
                                           send_done.Notify();
                                         },
                                     }),
              IsOk());

  // Immediately tear down the receiver as soon as its receive callback fires;
  // all ACKs must already be written to the socket so the sender succeeds.
  ASSERT_TRUE(recv_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(recv_status, Status::kSuccess);
  pair.engine_b.reset();

  ASSERT_TRUE(send_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(send_status, Status::kSuccess);
  EXPECT_EQ(dst, src);
}

TEST(EngineEndToEndTest, MultiPeerDisconnectIsolatesConcurrentPeerTransfers) {
  Config cfg;
  cfg.num_conns_per_peer = 2;
  cfg.allowed_devices = {"lo"};

  HostInfo host_r;
  HostInfo host_a;
  HostInfo host_b;
  host_r.control_plane_listener = Endpoint::Create("127.0.0.1:30100");
  host_a.control_plane_listener = Endpoint::Create("127.0.0.1:30101");
  host_b.control_plane_listener = Endpoint::Create("127.0.0.1:30102");

  const Metadata kMetaWarmA = {1};
  const Metadata kMetaWarmB = {2};
  const Metadata kMetaHoldB = {3};
  const Metadata kMetaAfterA = {4};

  std::vector<Byte> warm_src_a(256, 0x1A);
  std::vector<Byte> warm_dst_a(256, 0);
  std::vector<Byte> warm_src_b(256, 0x2B);
  std::vector<Byte> warm_dst_b(256, 0);
  std::vector<Byte> hold_src_b(kChunkSize + 128, 0x3C);
  std::vector<Byte> hold_dst_b(hold_src_b.size(), 0);
  std::vector<Byte> post_src_b(1024, 0x4D);
  std::vector<Byte> post_dst_b(post_src_b.size(), 0);

  absl::Notification b_entered_resolve;
  absl::Notification b_release_resolve;
  // Declare callback-captured sync/status locals before the engines so early
  // `ASSERT_*` unwinds tear down engines (and join workers) first.
  absl::Notification warm_a_done;
  absl::Notification warm_b_done;
  Status warm_a_status = Status::kInProgress;
  Status warm_b_status = Status::kInProgress;
  absl::Notification r_to_b_done;
  Status r_to_b_status = Status::kInProgress;
  absl::Notification r_to_a_done;
  Status r_to_a_status = Status::kInProgress;
  absl::Notification post_b_done;
  Status post_b_status = Status::kInProgress;

  auto lookup_r = [&](const PeerId& p) -> absl::StatusOr<HostInfo> {
    if (p == host_a.control_plane_listener) return host_a;
    if (p == host_b.control_plane_listener) return host_b;
    return absl::NotFoundError("unknown peer");
  };
  auto lookup_to_r = [&](const PeerId& p) -> absl::StatusOr<HostInfo> {
    if (p == host_r.control_plane_listener) return host_r;
    return absl::NotFoundError("unknown peer");
  };

  auto engine_r = Engine::Create(
      cfg, host_r, lookup_r, /*recv_post_callback=*/nullptr,
      [&](const Metadata&, const Metadata& rm) -> absl::Span<Byte> {
        if (rm == kMetaWarmA) return absl::MakeSpan(warm_dst_a);
        if (rm == kMetaWarmB) return absl::MakeSpan(warm_dst_b);
        if (rm == kMetaAfterA) return absl::MakeSpan(post_dst_b);
        return {};
      });
  auto engine_a = Engine::Create(cfg, host_a, lookup_to_r);
  auto engine_b = Engine::Create(
      cfg, host_b, lookup_to_r, /*recv_post_callback=*/nullptr,
      [&](const Metadata&, const Metadata& rm) -> absl::Span<Byte> {
        if (rm == kMetaHoldB) {
          b_entered_resolve.Notify();
          b_release_resolve.WaitForNotification();
          return absl::MakeSpan(hold_dst_b);
        }
        return {};
      });
  // Unblock engine_b's resolver before destroying engines on early exit.
  struct NotifyGuard {
    absl::Notification& n;
    ~NotifyGuard() {
      if (!n.HasBeenNotified()) n.Notify();
    }
  } release_guard{b_release_resolve};
  ASSERT_THAT(engine_r, NotNull());
  ASSERT_THAT(engine_a, NotNull());
  ASSERT_THAT(engine_b, NotNull());

  // Establish warm channels from both peers to engine_r. Both peers allocate
  // Handle(1) independently, exercising per-peer responder isolation.
  const std::vector<Request> warm_a_reqs = {{.op = Op::kWrite,
                                             .laddr = warm_src_a.data(),
                                             .len = warm_src_a.size(),
                                             .metadata = kMetaWarmA}};
  const std::vector<Request> warm_b_reqs = {{.op = Op::kWrite,
                                             .laddr = warm_src_b.data(),
                                             .len = warm_src_b.size(),
                                             .metadata = kMetaWarmB}};
  ASSERT_THAT(engine_a->Enqueue(host_r.control_plane_listener,
                                Engine::Item{
                                    .requests = warm_a_reqs,
                                    .on_complete = [&](Status s) {
                                      warm_a_status = s;
                                      warm_a_done.Notify();
                                    },
                                }),
              IsOk());
  ASSERT_THAT(engine_b->Enqueue(host_r.control_plane_listener,
                                Engine::Item{
                                    .requests = warm_b_reqs,
                                    .on_complete = [&](Status s) {
                                      warm_b_status = s;
                                      warm_b_done.Notify();
                                    },
                                }),
              IsOk());
  ASSERT_TRUE(warm_a_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  ASSERT_TRUE(warm_b_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(warm_a_status, Status::kSuccess);
  EXPECT_EQ(warm_b_status, Status::kSuccess);
  EXPECT_EQ(warm_dst_a, warm_src_a);
  EXPECT_EQ(warm_dst_b, warm_src_b);

  // Hold a write from engine_r to engine_b in-flight inside engine_b's
  // resolver while tearing down engine_a.
  const std::vector<Request> hold_b_reqs = {{.op = Op::kWrite,
                                             .laddr = hold_src_b.data(),
                                             .len = hold_src_b.size(),
                                             .metadata = kMetaHoldB}};
  ASSERT_THAT(engine_r->Enqueue(host_b.control_plane_listener,
                                Engine::Item{
                                    .requests = hold_b_reqs,
                                    .on_complete = [&](Status s) {
                                      r_to_b_status = s;
                                      r_to_b_done.Notify();
                                    },
                                }),
              IsOk());
  ASSERT_TRUE(
      b_entered_resolve.WaitForNotificationWithTimeout(absl::Seconds(10)));

  // Tear down engine_a and confirm engine_r fails its transfer to engine_a
  // without disturbing engine_b's in-flight transfer.
  engine_a.reset();
  const std::vector<Request> fail_a_reqs = {
      {.op = Op::kWrite, .laddr = warm_src_a.data(), .len = warm_src_a.size()}};
  ASSERT_THAT(engine_r->Enqueue(host_a.control_plane_listener,
                                Engine::Item{
                                    .requests = fail_a_reqs,
                                    .on_complete = [&](Status s) {
                                      r_to_a_status = s;
                                      r_to_a_done.Notify();
                                    },
                                }),
              IsOk());
  ASSERT_TRUE(r_to_a_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(r_to_a_status, Status::kFailure);
  EXPECT_FALSE(r_to_b_done.HasBeenNotified());

  // Release engine_b's resolver and verify both the in-flight transfer and a
  // follow-up transfer from engine_b succeed intact.
  b_release_resolve.Notify();
  ASSERT_TRUE(r_to_b_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(r_to_b_status, Status::kSuccess);
  EXPECT_EQ(hold_dst_b, hold_src_b);

  const std::vector<Request> post_b_reqs = {{.op = Op::kWrite,
                                             .laddr = post_src_b.data(),
                                             .len = post_src_b.size(),
                                             .metadata = kMetaAfterA}};
  ASSERT_THAT(engine_b->Enqueue(host_r.control_plane_listener,
                                Engine::Item{
                                    .requests = post_b_reqs,
                                    .on_complete = [&](Status s) {
                                      post_b_status = s;
                                      post_b_done.Notify();
                                    },
                                }),
              IsOk());
  ASSERT_TRUE(post_b_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(post_b_status, Status::kSuccess);
  EXPECT_EQ(post_dst_b, post_src_b);
}

TEST(EngineEndToEndTest, SlowResolveOnOnePeerDoesNotBlockAnotherPeer) {
  Config cfg;
  cfg.num_conns_per_peer = 1;
  cfg.allowed_devices = {"lo"};

  HostInfo host_r;
  HostInfo host_a;
  HostInfo host_b;
  host_r.control_plane_listener = Endpoint::Create("127.0.0.1:30110");
  host_a.control_plane_listener = Endpoint::Create("127.0.0.1:30111");
  host_b.control_plane_listener = Endpoint::Create("127.0.0.1:30112");

  const Metadata kMetaWarmA = {10};
  const Metadata kMetaWarmB = {11};
  const Metadata kMetaSlowA = {12};
  const Metadata kMetaFastB = {13};

  std::vector<Byte> warm_src_a(64, 0x11);
  std::vector<Byte> warm_dst_a(64, 0);
  std::vector<Byte> warm_src_b(64, 0x22);
  std::vector<Byte> warm_dst_b(64, 0);
  std::vector<Byte> slow_src_a(256, 0x33);
  std::vector<Byte> slow_dst_a(256, 0);
  std::vector<Byte> fast_src_b(256, 0x44);
  std::vector<Byte> fast_dst_b(256, 0);

  absl::Notification a_entered_resolve;
  absl::Notification a_release_resolve;
  // Declare callback-captured sync/status locals before the engines so early
  // `ASSERT_*` unwinds tear down engines (and join workers) first.
  absl::Notification done_a;
  absl::Notification done_b;
  absl::Notification slow_a_done;
  Status slow_a_status = Status::kInProgress;
  absl::Notification fast_b_done;
  Status fast_b_status = Status::kInProgress;

  auto lookup_r = [&](const PeerId& p) -> absl::StatusOr<HostInfo> {
    if (p == host_a.control_plane_listener) return host_a;
    if (p == host_b.control_plane_listener) return host_b;
    return absl::NotFoundError("unknown peer");
  };
  auto lookup_to_r = [&](const PeerId& p) -> absl::StatusOr<HostInfo> {
    if (p == host_r.control_plane_listener) return host_r;
    return absl::NotFoundError("unknown peer");
  };

  auto engine_r = Engine::Create(
      cfg, host_r, lookup_r, /*recv_post_callback=*/nullptr,
      [&](const Metadata&, const Metadata& rm) -> absl::Span<Byte> {
        if (rm == kMetaWarmA) return absl::MakeSpan(warm_dst_a);
        if (rm == kMetaWarmB) return absl::MakeSpan(warm_dst_b);
        if (rm == kMetaSlowA) {
          a_entered_resolve.Notify();
          a_release_resolve.WaitForNotification();
          return absl::MakeSpan(slow_dst_a);
        }
        if (rm == kMetaFastB) return absl::MakeSpan(fast_dst_b);
        return {};
      });
  auto engine_a = Engine::Create(cfg, host_a, lookup_to_r);
  auto engine_b = Engine::Create(cfg, host_b, lookup_to_r);
  // Unblock engine_r's resolver before destroying engines on early exit.
  struct NotifyGuard {
    absl::Notification& n;
    ~NotifyGuard() {
      if (!n.HasBeenNotified()) n.Notify();
    }
  } release_guard{a_release_resolve};
  ASSERT_THAT(engine_r, NotNull());
  ASSERT_THAT(engine_a, NotNull());
  ASSERT_THAT(engine_b, NotNull());

  // Connect A first, then B, so peer-spread places their single channels on
  // distinct loopback workers on engine_r.
  {
    const std::vector<Request> reqs = {{.op = Op::kWrite,
                                        .laddr = warm_src_a.data(),
                                        .len = warm_src_a.size(),
                                        .metadata = kMetaWarmA}};
    ASSERT_THAT(engine_a->Enqueue(host_r.control_plane_listener,
                                  Engine::Item{
                                      .requests = reqs,
                                      .on_complete =
                                          [&](Status s) {
                                            EXPECT_EQ(s, Status::kSuccess);
                                            done_a.Notify();
                                          },
                                  }),
                IsOk());
    ASSERT_TRUE(done_a.WaitForNotificationWithTimeout(absl::Seconds(10)));
  }
  {
    const std::vector<Request> reqs = {{.op = Op::kWrite,
                                        .laddr = warm_src_b.data(),
                                        .len = warm_src_b.size(),
                                        .metadata = kMetaWarmB}};
    ASSERT_THAT(engine_b->Enqueue(host_r.control_plane_listener,
                                  Engine::Item{
                                      .requests = reqs,
                                      .on_complete =
                                          [&](Status s) {
                                            EXPECT_EQ(s, Status::kSuccess);
                                            done_b.Notify();
                                          },
                                  }),
                IsOk());
    ASSERT_TRUE(done_b.WaitForNotificationWithTimeout(absl::Seconds(10)));
  }

  // Park A inside engine_r's resolve callback (holding A's responder mutex).
  const std::vector<Request> slow_reqs = {{.op = Op::kWrite,
                                           .laddr = slow_src_a.data(),
                                           .len = slow_src_a.size(),
                                           .metadata = kMetaSlowA}};
  ASSERT_THAT(engine_a->Enqueue(host_r.control_plane_listener,
                                Engine::Item{
                                    .requests = slow_reqs,
                                    .on_complete =
                                        [&](Status s) {
                                          slow_a_status = s;
                                          slow_a_done.Notify();
                                        },
                                }),
              IsOk());
  ASSERT_TRUE(
      a_entered_resolve.WaitForNotificationWithTimeout(absl::Seconds(10)));

  // B's write must register, receive, and complete while A holds its own
  // responder lock.
  const std::vector<Request> fast_reqs = {{.op = Op::kWrite,
                                           .laddr = fast_src_b.data(),
                                           .len = fast_src_b.size(),
                                           .metadata = kMetaFastB}};
  ASSERT_THAT(engine_b->Enqueue(host_r.control_plane_listener,
                                Engine::Item{
                                    .requests = fast_reqs,
                                    .on_complete =
                                        [&](Status s) {
                                          fast_b_status = s;
                                          fast_b_done.Notify();
                                        },
                                }),
              IsOk());
  ASSERT_TRUE(fast_b_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(fast_b_status, Status::kSuccess);
  EXPECT_EQ(fast_dst_b, fast_src_b);
  EXPECT_FALSE(slow_a_done.HasBeenNotified());

  // Unblock A and verify its write completes cleanly as well.
  a_release_resolve.Notify();
  ASSERT_TRUE(slow_a_done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(slow_a_status, Status::kSuccess);
  EXPECT_EQ(slow_dst_a, slow_src_a);
}

}  // namespace
}  // namespace peregrine::internal::testing
