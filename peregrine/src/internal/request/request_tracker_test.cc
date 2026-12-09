#include "peregrine/src/internal/request/request_tracker.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/chunk_test_util.h"
#include "peregrine/src/internal/chunk/chunk_tracker.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_event.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/clock.h"

namespace peregrine::internal::testing {
namespace {

using ::testing::UnorderedElementsAre;

class RequestTrackerTest : public ::testing::Test {
 protected:
  RequestTrackerTest()
      : metrics_(),
        tracer_(TraceConfig{.sample_every_n = 0}),
        rt_(metrics_, tracer_, /*recv_post_callback=*/nullptr,
            [](const Metadata&, const Metadata&) -> absl::Span<Byte> {
              return absl::MakeSpan(
                  reinterpret_cast<Byte*>(kBufferBaseAddr.value()), 4096);
            }) {
    CHECK(rt_.IsEmpty());
    CHECK_EQ(rt_.Check(kHandle), Status::kNotFound);
  }

 protected:
  EngineMetrics metrics_;
  TraceRecorder tracer_;
  RequestTracker rt_;
};

TEST_F(RequestTrackerTest, Send) {
  RequestTracker::OnComplete on_complete = nullptr;
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), std::move(on_complete),
                      TraceContext{}));
  ChunkTracker& send = rt_.FindOrCreate(kHandle, kReqId, kNumChunks);

  for (int i = 0; i < kNumChunks; ++i) {
    EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);
    const chunk_t index(i);
    send.Set(index);
  }
  EXPECT_EQ(rt_.Check(kHandle), Status::kSuccess);

  rt_.Remove(kHandle);
  EXPECT_TRUE(rt_.IsEmpty());
  EXPECT_EQ(rt_.Check(kHandle), Status::kNotFound);
}

TEST_F(RequestTrackerTest, Recv) {
  RequestTracker::OnComplete on_complete = nullptr;
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), std::move(on_complete),
                      TraceContext{}));
  ChunkTracker& recv = rt_.FindOrCreate(kHandle, kReqId, kNumChunks);

  for (int i = 0; i < kNumChunks; ++i) {
    EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);
    const chunk_t index(i);
    ASSERT_EQ(recv.Acquire(index), ChunkTracker::ChunkStatus::kEmpty);
    recv.Release(index, /*success=*/true);
  }
  EXPECT_EQ(rt_.Check(kHandle), Status::kSuccess);

  rt_.Remove(kHandle);
  EXPECT_TRUE(rt_.IsEmpty());
  EXPECT_EQ(rt_.Check(kHandle), Status::kNotFound);
}

TEST_F(RequestTrackerTest, SetMethod) {
  RequestTracker::OnComplete on_complete = nullptr;
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), std::move(on_complete),
                      TraceContext{}));
  rt_.FindOrCreate(kHandle, kReqId, kNumChunks);
  for (int i = 0; i < kNumChunks; ++i) {
    EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);
    rt_.Update(kHandle, kReqId, chunk_t(i), /*worker_id=*/0);
  }
  EXPECT_EQ(rt_.Check(kHandle), Status::kSuccess);

  rt_.Remove(kHandle);
  EXPECT_TRUE(rt_.IsEmpty());
}

TEST_F(RequestTrackerTest, CompletionCallbackSingleRequest) {
  int callback_count = 0;
  Status completed_status = Status::kNotFound;
  auto on_complete = [&](Status s) {
    ++callback_count;
    completed_status = s;
  };
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), std::move(on_complete),
                      TraceContext{}));
  rt_.FindOrCreate(kHandle, kReqId, kNumChunks);

  for (int i = 0; i < kNumChunks; ++i) {
    EXPECT_EQ(callback_count, 0);
    EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);
    rt_.Update(kHandle, kReqId, chunk_t(i), /*worker_id=*/0);
  }

  EXPECT_EQ(callback_count, 1);
  EXPECT_EQ(completed_status, Status::kSuccess);
  EXPECT_TRUE(rt_.IsEmpty());
  EXPECT_EQ(rt_.Check(kHandle), Status::kNotFound);
}

TEST_F(RequestTrackerTest, CompletionCallbackMultipleRequests) {
  int callback_count = 0;
  Status completed_status = Status::kNotFound;
  auto on_complete = [&](Status s) {
    ++callback_count;
    completed_status = s;
  };
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), std::move(on_complete),
                      TraceContext{}));
  rt_.FindOrCreate(kHandle, kReqId, kNumChunks);
  rt_.FindOrCreate(kHandle, kReqId2, kNumChunks);

  // Complete first request.
  for (int i = 0; i < kNumChunks; ++i) {
    rt_.Update(kHandle, kReqId, chunk_t(i), /*worker_id=*/0);
  }
  EXPECT_EQ(callback_count, 0);
  EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);

  // Complete second request partially.
  for (int i = 0; i < kNumChunks - 1; ++i) {
    rt_.Update(kHandle, kReqId2, chunk_t(i), /*worker_id=*/0);
  }
  EXPECT_EQ(callback_count, 0);
  EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);

  // Complete second request fully.
  rt_.Update(kHandle, kReqId2, chunk_t(kNumChunks - 1), /*worker_id=*/0);
  EXPECT_EQ(callback_count, 1);
  EXPECT_EQ(completed_status, Status::kSuccess);
  EXPECT_TRUE(rt_.IsEmpty());
  EXPECT_EQ(rt_.Check(kHandle), Status::kNotFound);
}

TEST_F(RequestTrackerTest, MultipleRequestsPartialProgress) {
  RequestTracker::OnComplete on_complete = nullptr;
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), std::move(on_complete),
                      TraceContext{}));
  rt_.FindOrCreate(kHandle, kReqId, kNumChunks);
  rt_.FindOrCreate(kHandle, kReqId2, kNumChunks);

  // Complete the first request.
  for (int i = 0; i < kNumChunks; ++i) {
    rt_.Update(kHandle, kReqId, chunk_t(i), /*worker_id=*/0);
  }
  EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);

  // Complete the second request.
  for (int i = 0; i < kNumChunks; ++i) {
    rt_.Update(kHandle, kReqId2, chunk_t(i), /*worker_id=*/0);
  }
  EXPECT_EQ(rt_.Check(kHandle), Status::kSuccess);
}

TEST_F(RequestTrackerTest, RecvRequestInfo) {
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = kNumChunks,
       .raddr = kBufferBaseAddr,
       .total_len = 2048,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };

  ASSERT_TRUE(rt_.Add(kHandle, reqs, util::MonoNowUs()));
  // Duplicate POST_INFO is idempotent.
  EXPECT_TRUE(rt_.Add(kHandle, reqs, util::MonoNowUs()));
  EXPECT_EQ(rt_.GetChunkAddr(kHandle, kReqId, 512, 64),
            reinterpret_cast<Byte*>(kBufferBaseAddr.value() + 512));

  ChunkTracker& recv = rt_.Find(kHandle, kReqId);
  for (int i = 0; i < kNumChunks; ++i) {
    EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);
    const chunk_t index(i);
    ASSERT_EQ(recv.Acquire(index), ChunkTracker::ChunkStatus::kEmpty);
    recv.Release(index, /*success=*/true);
  }
  EXPECT_EQ(rt_.Check(kHandle), Status::kSuccess);
}

TEST_F(RequestTrackerTest, PollTraceEvents) {
  tracer_.Configure(TraceConfig{.sample_every_n = 1});
  const TraceContext trace_ctx = tracer_.MaybeStartTrace();
  ASSERT_TRUE(trace_ctx.is_traced);
  ASSERT_TRUE(
      rt_.Add(kHandle, util::MonoNowUs(), /*on_complete=*/nullptr, trace_ctx));
  ChunkTracker& send = rt_.FindOrCreate(kHandle, kReqId, /*num_chunks=*/1);

  EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);
  send.Set(chunk_t(0));
  EXPECT_EQ(rt_.Check(kHandle), Status::kSuccess);
  rt_.Remove(kHandle);

  const std::vector<TraceEvent> events = tracer_.Buffer().Snapshot();
  ASSERT_EQ(events.size(), 1);
  EXPECT_EQ(events[0].stage, TraceStage::kPollReaped);
  EXPECT_EQ(events[0].handle, kHandle.value());
  EXPECT_GT(events[0].timestamp_us, 0);
}

TEST_F(RequestTrackerTest, CompletionTraceEvents) {
  tracer_.Configure(TraceConfig{.sample_every_n = 1});
  const TraceContext trace_ctx = tracer_.MaybeStartTrace();
  ASSERT_TRUE(trace_ctx.is_traced);

  // 1. Polled handle: records kRequestDone and kAllRequestsDone on the last
  // chunk only.
  ASSERT_TRUE(
      rt_.Add(kHandle, util::MonoNowUs(), /*on_complete=*/nullptr, trace_ctx));
  rt_.FindOrCreate(kHandle, kReqId, /*num_chunks=*/2);
  rt_.Update(kHandle, kReqId, chunk_t(0), /*worker_id=*/3);
  rt_.Update(kHandle, kReqId, chunk_t(1), /*worker_id=*/3);

  // 2. Callback handle: records kRequestDone, kAllRequestsDone, and
  // kCallbackDone.
  constexpr Handle kHandle2(0x5678);
  bool callback_invoked = false;
  ASSERT_TRUE(rt_.Add(
      kHandle2, util::MonoNowUs(), [&](Status) { callback_invoked = true; },
      trace_ctx));
  rt_.FindOrCreate(kHandle2, kReqId, /*num_chunks=*/1);
  rt_.Update(kHandle2, kReqId, chunk_t(0), /*worker_id=*/4);
  EXPECT_TRUE(callback_invoked);

  const std::vector<TraceEvent> events = tracer_.Buffer().Snapshot();
  ASSERT_EQ(events.size(), 5);
  EXPECT_EQ(events[0].stage, TraceStage::kRequestDone);
  EXPECT_EQ(events[0].handle, kHandle.value());
  EXPECT_EQ(events[0].reqid, kReqId.value());
  EXPECT_EQ(events[0].chunk_idx, 1);
  EXPECT_EQ(events[0].worker_id, 3);

  EXPECT_EQ(events[1].stage, TraceStage::kAllRequestsDone);
  EXPECT_EQ(events[1].handle, kHandle.value());
  EXPECT_EQ(events[1].reqid, kReqId.value());
  EXPECT_EQ(events[1].chunk_idx, 1);
  EXPECT_EQ(events[1].worker_id, 3);

  EXPECT_EQ(events[2].stage, TraceStage::kRequestDone);
  EXPECT_EQ(events[2].handle, kHandle2.value());
  EXPECT_EQ(events[2].worker_id, 4);

  EXPECT_EQ(events[3].stage, TraceStage::kAllRequestsDone);
  EXPECT_EQ(events[3].handle, kHandle2.value());
  EXPECT_EQ(events[3].worker_id, 4);

  EXPECT_EQ(events[4].stage, TraceStage::kCallbackDone);
  EXPECT_EQ(events[4].handle, kHandle2.value());
  EXPECT_EQ(events[4].worker_id, 4);
}

TEST_F(RequestTrackerTest, RequestDoneTraceEventsPerRequest) {
  tracer_.Configure(TraceConfig{.sample_every_n = 1});
  const TraceContext trace_ctx = tracer_.MaybeStartTrace();
  ASSERT_TRUE(trace_ctx.is_traced);
  ASSERT_TRUE(
      rt_.Add(kHandle, util::MonoNowUs(), /*on_complete=*/nullptr, trace_ctx));
  rt_.FindOrCreate(kHandle, kReqId, /*num_chunks=*/2);
  rt_.FindOrCreate(kHandle, kReqId2, /*num_chunks=*/1);

  rt_.Update(kHandle, kReqId, chunk_t(0), /*worker_id=*/1);
  EXPECT_EQ(tracer_.Buffer().TotalRecorded(), 0);
  rt_.Update(kHandle, kReqId, chunk_t(1), /*worker_id=*/2);
  rt_.Update(kHandle, kReqId2, chunk_t(0), /*worker_id=*/3);

  const std::vector<TraceEvent> events = tracer_.Buffer().Snapshot();
  ASSERT_EQ(events.size(), 3);
  EXPECT_EQ(events[0].stage, TraceStage::kRequestDone);
  EXPECT_EQ(events[0].reqid, kReqId.value());
  EXPECT_EQ(events[0].chunk_idx, 1);
  EXPECT_EQ(events[0].worker_id, 2);

  EXPECT_EQ(events[1].stage, TraceStage::kRequestDone);
  EXPECT_EQ(events[1].reqid, kReqId2.value());
  EXPECT_EQ(events[1].chunk_idx, 0);
  EXPECT_EQ(events[1].worker_id, 3);

  EXPECT_EQ(events[2].stage, TraceStage::kAllRequestsDone);
  EXPECT_EQ(events[2].reqid, kReqId2.value());
  EXPECT_EQ(events[2].worker_id, 3);
}

TEST_F(RequestTrackerTest, RecvPostCallback) {
  constexpr Metadata kReqMeta1 = {1, 2, 3};
  constexpr Metadata kReqMeta2 = {4, 5, 6};
  constexpr Metadata kPostMeta = {7, 8, 9};
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = kNumChunks,
       .raddr = kBufferBaseAddr,
       .total_len = 2048,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous},
       .metadata = kReqMeta1},
      {.reqid = kReqId2,
       .nchunks = kNumChunks,
       .raddr = kBufferBaseAddr,
       .total_len = 2048,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous},
       .metadata = kReqMeta2},
  };

  struct PostEvent {
    Status status;
    Metadata post_meta;
    std::vector<Metadata> req_metas;
  };
  std::vector<PostEvent> post_events;
  RequestTracker rt(
      metrics_, tracer_,
      [&](Status s, const Metadata& post_meta,
          absl::Span<const Metadata> req_metas) {
        post_events.push_back(PostEvent{
            .status = s,
            .post_meta = post_meta,
            .req_metas =
                std::vector<Metadata>(req_metas.begin(), req_metas.end()),
        });
      },
      [](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(reinterpret_cast<Byte*>(kBufferBaseAddr.value()),
                              4096);
      });

  ASSERT_TRUE(rt.Add(kHandle, reqs, util::MonoNowUs(), kPostMeta));

  ChunkTracker& recv1 = rt.Find(kHandle, kReqId);
  for (int i = 0; i < kNumChunks - 1; ++i) {
    const chunk_t index(i);
    ASSERT_EQ(recv1.Acquire(index), ChunkTracker::ChunkStatus::kEmpty)
        << "i=" << i;
    EXPECT_FALSE(recv1.Release(index, /*success=*/true)) << "i=" << i;
  }
  const chunk_t last_index(kNumChunks - 1);
  ASSERT_EQ(recv1.Acquire(last_index), ChunkTracker::ChunkStatus::kEmpty);
  ASSERT_TRUE(recv1.Release(last_index, /*success=*/true));
  rt.OnReqComplete(kHandle);
  EXPECT_TRUE(post_events.empty());

  // Duplicate Add after partial progress must not reset pending_reqs or
  // metadata.
  EXPECT_TRUE(rt.Add(kHandle, reqs, util::MonoNowUs(), Metadata{9, 9, 9}));

  ChunkTracker& recv2 = rt.Find(kHandle, kReqId2);
  for (int i = 0; i < kNumChunks - 1; ++i) {
    const chunk_t index(i);
    ASSERT_EQ(recv2.Acquire(index), ChunkTracker::ChunkStatus::kEmpty)
        << "i=" << i;
    EXPECT_FALSE(recv2.Release(index, /*success=*/true)) << "i=" << i;
  }
  ASSERT_EQ(recv2.Acquire(last_index), ChunkTracker::ChunkStatus::kEmpty);
  ASSERT_TRUE(recv2.Release(last_index, /*success=*/true));
  rt.OnReqComplete(kHandle);

  ASSERT_EQ(post_events.size(), 1);
  EXPECT_EQ(post_events[0].status, Status::kSuccess);
  EXPECT_EQ(post_events[0].post_meta, kPostMeta);
  EXPECT_THAT(post_events[0].req_metas,
              UnorderedElementsAre(kReqMeta1, kReqMeta2));
  EXPECT_EQ(rt.Check(kHandle), Status::kSuccess);
}

TEST_F(RequestTrackerTest, ResolveAddrCallback) {
  constexpr Metadata kPostMeta = {7, 8, 9};
  constexpr Metadata kReqMeta1 = {1, 2, 3};
  constexpr Metadata kReqMeta2 = {4, 5, 6};
  Byte buf1[1024] = {};
  Byte buf2[1024] = {};
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = kNumChunks,
       .raddr = kBufferBaseAddr,
       .total_len = sizeof(buf1),
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous},
       .metadata = kReqMeta1},
      {.reqid = kReqId2,
       .nchunks = kNumChunks,
       .raddr = addr_t(0),
       .total_len = sizeof(buf2),
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous},
       .metadata = kReqMeta2},
  };

  // Without `resolve_addr_callback`, incoming requests on receiver fail `Add`
  // even when the sender provides a non-zero `raddr`.
  RequestTracker rt_no_resolve(metrics_, tracer_);
  EXPECT_FALSE(rt_no_resolve.Add(kHandle, reqs, util::MonoNowUs(), kPostMeta));
  EXPECT_EQ(rt_no_resolve.Check(kHandle), Status::kFailure);

  int resolve_calls = 0;
  RequestTracker rt(metrics_, tracer_, /*recv_post_callback=*/nullptr,
                    [&](const Metadata& post_meta,
                        const Metadata& req_meta) -> absl::Span<Byte> {
                      ++resolve_calls;
                      if (post_meta != kPostMeta) return {};
                      if (req_meta == kReqMeta1) return absl::MakeSpan(buf1);
                      if (req_meta == kReqMeta2) return absl::MakeSpan(buf2);
                      if (req_meta == Metadata{9, 9, 9}) {
                        return absl::MakeSpan(buf1, 0);
                      }
                      if (req_meta == Metadata{8, 8, 8}) {
                        return absl::MakeSpan(
                            reinterpret_cast<Byte*>(
                                std::numeric_limits<uintptr_t>::max() - 16),
                            32);
                      }
                      return {};
                    });

  // A request whose required extent exceeds the resolved buffer span is
  // rejected by `RequestTracker::Add` even when the callback returns a non-null
  // buffer.
  const RequestInfo oversized_reqs[] = {
      {.reqid = kReqId,
       .nchunks = kNumChunks,
       .raddr = kBufferBaseAddr,
       .total_len = sizeof(buf1) + 1,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous},
       .metadata = kReqMeta1},
  };
  EXPECT_FALSE(
      rt.Add(Handle(0x7777), oversized_reqs, util::MonoNowUs(), kPostMeta));
  EXPECT_EQ(resolve_calls, 1);

  // Zero-size and address-wrapping spans are also rejected.
  const RequestInfo zero_span_reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = kBufferBaseAddr,
       .total_len = 1,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous},
       .metadata = {9, 9, 9}},
  };
  EXPECT_FALSE(
      rt.Add(Handle(0x7778), zero_span_reqs, util::MonoNowUs(), kPostMeta));
  const RequestInfo wrap_span_reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = kBufferBaseAddr,
       .total_len = 16,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous},
       .metadata = {8, 8, 8}},
  };
  EXPECT_FALSE(
      rt.Add(Handle(0x7779), wrap_span_reqs, util::MonoNowUs(), kPostMeta));
  resolve_calls = 0;

  ASSERT_TRUE(rt.Add(kHandle, reqs, util::MonoNowUs(), kPostMeta));
  EXPECT_EQ(resolve_calls, 2);

  // Duplicate `Add` is idempotent and does not re-invoke callback.
  EXPECT_TRUE(rt.Add(kHandle, reqs, util::MonoNowUs(), kPostMeta));
  EXPECT_EQ(resolve_calls, 2);

  EXPECT_EQ(rt.GetChunkAddr(kHandle, kReqId, 128, 64), buf1 + 128);
  EXPECT_EQ(rt.GetChunkAddr(kHandle, kReqId2, 256, 64), buf2 + 256);
  EXPECT_EQ(rt.GetChunkAddr(Handle(0x9999), kReqId, 0, 64), nullptr);

  // Chunk bounds checking: zero length, out-of-bounds offset/length, and
  // 64-bit wraparound offsets are rejected.
  EXPECT_EQ(rt.GetChunkAddr(kHandle, kReqId, 0, 0), nullptr);
  EXPECT_EQ(rt.GetChunkAddr(kHandle, kReqId, sizeof(buf1), 1), nullptr);
  EXPECT_EQ(rt.GetChunkAddr(kHandle, kReqId, sizeof(buf1) - 32, 64), nullptr);
  const uint64_t wraparound_offset =
      kBufferBaseAddr.value() - reinterpret_cast<uintptr_t>(buf1);
  EXPECT_EQ(rt.GetChunkAddr(kHandle, kReqId, wraparound_offset, 64), nullptr);
}

TEST_F(RequestTrackerTest, RemoteAddRejectsInitiatorHandle) {
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = kBufferBaseAddr,
       .total_len = 1024,
       .op = Op::kRead,
       .recipe = {.type = RecipeType::kContiguous}},
  };

  RequestTracker rt_no_resolve(metrics_, tracer_);
  ASSERT_TRUE(rt_no_resolve.Add(kHandle, util::MonoNowUs(),
                                /*on_complete=*/nullptr, TraceContext{}));
  // A remote `PostInfo` arriving for `kHandle` before `AddInitiatorReqs` runs
  // must not populate the initiator entry or accept `req.raddr`.
  EXPECT_FALSE(rt_no_resolve.Add(kHandle, reqs, util::MonoNowUs()));
  EXPECT_EQ(rt_no_resolve.GetChunkAddr(kHandle, kReqId, 0, 64), nullptr);

  // Local initiator registration succeeds and populates the handle.
  EXPECT_TRUE(rt_no_resolve.AddInitiatorReqs(kHandle, reqs));
  EXPECT_EQ(rt_no_resolve.GetChunkAddr(kHandle, kReqId, 0, 64),
            reinterpret_cast<Byte*>(kBufferBaseAddr.value()));
}

TEST_F(RequestTrackerTest, ReadInitiatorCompletion) {
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = kBufferBaseAddr,
       .total_len = 1024,
       .op = Op::kRead,
       .recipe = {.type = RecipeType::kContiguous}},
  };

  int callback_count = 0;
  Status completed_status = Status::kNotFound;
  ASSERT_TRUE(rt_.Add(
      kHandle, util::MonoNowUs(),
      [&](Status s) {
        ++callback_count;
        completed_status = s;
      },
      TraceContext{}));
  ASSERT_TRUE(rt_.AddInitiatorReqs(kHandle, reqs));

  ChunkTracker& recv = rt_.Find(kHandle, kReqId);
  ASSERT_EQ(recv.Acquire(chunk_t(0)), ChunkTracker::ChunkStatus::kEmpty);
  ASSERT_TRUE(recv.Release(chunk_t(0), /*success=*/true));
  EXPECT_EQ(callback_count, 0);

  rt_.OnReqComplete(kHandle);
  EXPECT_EQ(callback_count, 1);
  EXPECT_EQ(completed_status, Status::kSuccess);
  EXPECT_TRUE(rt_.IsEmpty());
}

TEST_F(RequestTrackerTest, ReadResponderOnRecvRead) {
  constexpr Metadata kPostMeta = {7, 8, 9};
  constexpr Metadata kReqMeta = {1, 2, 3};
  const Endpoint kPeer = Endpoint::Create("127.0.0.1:9000");
  Byte buf[1024] = {};
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = kNumChunks,
       .raddr = addr_t(0),
       .total_len = sizeof(buf),
       .op = Op::kRead,
       .recipe = {.type = RecipeType::kContiguous},
       .metadata = kReqMeta},
  };

  int on_recv_read_calls = 0;
  Endpoint recv_peer;
  Handle recv_handle = kInvalidHandle;
  std::vector<RequestInfo> recv_reqs;
  RequestTracker rt(
      metrics_, tracer_, /*recv_post_callback=*/nullptr,
      [&](const Metadata& post_meta,
          const Metadata& req_meta) -> absl::Span<Byte> {
        return post_meta == kPostMeta && req_meta == kReqMeta
                   ? absl::MakeSpan(buf)
                   : absl::Span<Byte>{};
      },
      [&](const Endpoint& peer, Handle h, absl::Span<const RequestInfo> r) {
        ++on_recv_read_calls;
        recv_peer = peer;
        recv_handle = h;
        recv_reqs.assign(r.begin(), r.end());
      });

  ASSERT_TRUE(rt.Add(kHandle, reqs, util::MonoNowUs(), kPostMeta, kPeer));
  EXPECT_EQ(on_recv_read_calls, 1);
  EXPECT_EQ(recv_peer, kPeer);
  EXPECT_EQ(recv_handle, kHandle);
  ASSERT_EQ(recv_reqs.size(), 1);
  RequestInfo expected_req = reqs[0];
  expected_req.raddr = addr_t(reinterpret_cast<uintptr_t>(buf));
  EXPECT_EQ(recv_reqs[0], expected_req);
  // Responder `Op::kRead` entries must reject incoming `DataHeader` writes.
  EXPECT_EQ(rt.GetChunkAddr(kHandle, kReqId, 64, 64, kPeer), nullptr);

  // Duplicate `Add` is idempotent and does not re-invoke `on_recv_read`.
  EXPECT_TRUE(rt.Add(kHandle, reqs, util::MonoNowUs(), kPostMeta, kPeer));
  EXPECT_EQ(on_recv_read_calls, 1);
}

TEST_F(RequestTrackerTest, SameHandleDifferentPeers) {
  const Endpoint kPeer1 = Endpoint::Create("127.0.0.1:9001");
  const Endpoint kPeer2 = Endpoint::Create("127.0.0.1:9002");
  constexpr Metadata kPostMeta1 = {1, 1, 1};
  constexpr Metadata kPostMeta2 = {2, 2, 2};
  const RequestInfo reqs1[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = kBufferBaseAddr,
       .total_len = 1024,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };
  const RequestInfo reqs2[] = {
      {.reqid = kReqId2,
       .nchunks = 1,
       .raddr = addr_t(kBufferBaseAddr.value() + 1024),
       .total_len = 1024,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };

  std::vector<Metadata> completed_posts;
  RequestTracker rt(
      metrics_, tracer_,
      [&](Status s, const Metadata& post_meta,
          absl::Span<const Metadata> /*req_metas*/) {
        EXPECT_EQ(s, Status::kSuccess);
        completed_posts.push_back(post_meta);
      },
      [kPostMeta2](const Metadata& post_meta,
                   const Metadata&) -> absl::Span<Byte> {
        if (post_meta == kPostMeta2) {
          return absl::MakeSpan(
              reinterpret_cast<Byte*>(kBufferBaseAddr.value() + 1024), 1024);
        }
        return absl::MakeSpan(reinterpret_cast<Byte*>(kBufferBaseAddr.value()),
                              1024);
      });

  // Peer 1 registers and completes `kHandle`.
  ASSERT_TRUE(rt.Add(kHandle, reqs1, util::MonoNowUs(), kPostMeta1, kPeer1));
  ChunkTracker& recv1 = rt.Find(kHandle, kReqId, kPeer1);
  ASSERT_EQ(recv1.Acquire(chunk_t(0)), ChunkTracker::ChunkStatus::kEmpty);
  ASSERT_TRUE(recv1.Release(chunk_t(0), /*success=*/true));
  rt.OnReqComplete(kHandle, kPeer1);
  EXPECT_EQ(rt.Check(kHandle, kPeer1), Status::kSuccess);

  // Peer 2 registers the same `kHandle` with a different `ReqId` and completes
  // without colliding with Peer 1's retained entry.
  ASSERT_TRUE(rt.Add(kHandle, reqs2, util::MonoNowUs(), kPostMeta2, kPeer2));
  EXPECT_EQ(rt.Check(kHandle, kPeer2), Status::kInProgress);
  EXPECT_EQ(rt.GetChunkAddr(kHandle, kReqId2, 64, 64, kPeer2),
            reinterpret_cast<Byte*>(kBufferBaseAddr.value() + 1024 + 64));
  ChunkTracker& recv2 = rt.Find(kHandle, kReqId2, kPeer2);
  ASSERT_EQ(recv2.Acquire(chunk_t(0)), ChunkTracker::ChunkStatus::kEmpty);
  ASSERT_TRUE(recv2.Release(chunk_t(0), /*success=*/true));
  rt.OnReqComplete(kHandle, kPeer2);
  EXPECT_EQ(rt.Check(kHandle, kPeer2), Status::kSuccess);

  ASSERT_EQ(completed_posts.size(), 2);
  EXPECT_EQ(completed_posts[0], kPostMeta1);
  EXPECT_EQ(completed_posts[1], kPostMeta2);
}

TEST_F(RequestTrackerTest, RecvPostLatencyWrite) {
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = kBufferBaseAddr,
       .total_len = 1024,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
      {.reqid = kReqId2,
       .nchunks = 1,
       .raddr = kBufferBaseAddr,
       .total_len = 1024,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };

  ASSERT_TRUE(rt_.Add(kHandle, reqs, util::MonoNowUs()));

  ChunkTracker& recv1 = rt_.Find(kHandle, kReqId);
  ASSERT_EQ(recv1.Acquire(chunk_t(0)), ChunkTracker::ChunkStatus::kEmpty);
  ASSERT_TRUE(recv1.Release(chunk_t(0), /*success=*/true));
  rt_.OnReqComplete(kHandle);
  EXPECT_EQ(metrics_.recv_post_latency_us.Snapshot().Count(), 0);

  ChunkTracker& recv2 = rt_.Find(kHandle, kReqId2);
  ASSERT_EQ(recv2.Acquire(chunk_t(0)), ChunkTracker::ChunkStatus::kEmpty);
  ASSERT_TRUE(recv2.Release(chunk_t(0), /*success=*/true));
  rt_.OnReqComplete(kHandle);
  EXPECT_EQ(metrics_.recv_post_latency_us.Snapshot().Count(), 1);
  EXPECT_EQ(metrics_.write.e2e_latency_us.Snapshot().Count(), 0);
  EXPECT_EQ(metrics_.read.e2e_latency_us.Snapshot().Count(), 0);
}

TEST_F(RequestTrackerTest, RecvPostLatencyIgnoresDuplicatePostInfo) {
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = kBufferBaseAddr,
       .total_len = 1024,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };

  const uint64_t now_us = util::MonoNowUs();
  ASSERT_GT(now_us, 100);
  ASSERT_TRUE(rt_.Add(kHandle, reqs, now_us - 100));
  EXPECT_TRUE(rt_.Add(kHandle, reqs, now_us));

  ChunkTracker& recv = rt_.Find(kHandle, kReqId);
  ASSERT_EQ(recv.Acquire(chunk_t(0)), ChunkTracker::ChunkStatus::kEmpty);
  ASSERT_TRUE(recv.Release(chunk_t(0), /*success=*/true));
  rt_.OnReqComplete(kHandle);

  EXPECT_EQ(metrics_.recv_post_latency_us.Snapshot().Count(), 1);
  EXPECT_GE(metrics_.recv_post_latency_us.Sum(), 100);
}

TEST_F(RequestTrackerTest, RecvPostLatencyIgnoresRead) {
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = kBufferBaseAddr,
       .total_len = 1024,
       .op = Op::kRead,
       .recipe = {.type = RecipeType::kContiguous}},
  };

  ASSERT_TRUE(rt_.Add(kHandle, reqs, util::MonoNowUs()));
  rt_.OnReqComplete(kHandle);
  EXPECT_EQ(metrics_.recv_post_latency_us.Snapshot().Count(), 0);
}

TEST_F(RequestTrackerTest, AddressResolutionFailureNotifiesCallback) {
  int recv_post_calls = 0;
  int resolve_addr_calls = 0;
  Status notified_status = Status::kInProgress;
  auto recv_post_cb = [&](Status s, const Metadata&,
                          absl::Span<const Metadata>) {
    ++recv_post_calls;
    notified_status = s;
  };
  auto resolve_addr_cb = [&](const Metadata&,
                             const Metadata&) -> absl::Span<Byte> {
    ++resolve_addr_calls;
    return {};
  };

  RequestTracker rt(metrics_, tracer_, recv_post_cb, resolve_addr_cb);
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = addr_t(0),
       .total_len = 1024,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };

  EXPECT_FALSE(rt.Add(kHandle, reqs, util::MonoNowUs()));
  EXPECT_EQ(recv_post_calls, 1);
  EXPECT_EQ(resolve_addr_calls, 1);
  EXPECT_EQ(notified_status, Status::kFailure);
  EXPECT_EQ(rt.Check(kHandle), Status::kFailure);

  // Subsequent `Add` for the same failed handle (e.g. from another worker
  // receiving a broadcast `PostInfoHeader`) must not re-add the tracker or
  // invoke the callbacks again.
  EXPECT_FALSE(rt.Add(kHandle, reqs, util::MonoNowUs()));
  EXPECT_EQ(recv_post_calls, 1);
  EXPECT_EQ(resolve_addr_calls, 1);
  EXPECT_EQ(rt.Check(kHandle), Status::kFailure);
}

TEST_F(RequestTrackerTest, FailCompletesInitiator) {
  Status completed_status = Status::kInProgress;
  auto on_complete = [&](Status s) { completed_status = s; };

  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), on_complete, TraceContext{}));
  EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);

  EXPECT_TRUE(rt_.Fail(kHandle, Status::kFailure));
  EXPECT_EQ(completed_status, Status::kFailure);
  EXPECT_EQ(rt_.Check(kHandle), Status::kNotFound);

  // Subsequent call fails because handle was already removed.
  EXPECT_FALSE(rt_.Fail(kHandle, Status::kFailure));
}

TEST_F(RequestTrackerTest, FailMarksPolledInitiatorFailedUntilRemoved) {
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), /*on_complete=*/nullptr,
                      TraceContext{}));
  EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);

  EXPECT_TRUE(rt_.Fail(kHandle, Status::kFailure));
  EXPECT_EQ(rt_.Check(kHandle), Status::kFailure);

  // Subsequent fail is a no-op while already failed.
  EXPECT_FALSE(rt_.Fail(kHandle, Status::kFailure));

  rt_.Remove(kHandle);
  EXPECT_EQ(rt_.Check(kHandle), Status::kNotFound);
}

TEST_F(RequestTrackerTest, AddPreservesCallbackOnCollision) {
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), /*on_complete=*/nullptr,
                      TraceContext{}));

  bool called = false;
  RequestTracker::OnComplete cb = [&](Status) { called = true; };
  EXPECT_FALSE(
      rt_.Add(kHandle, util::MonoNowUs(), std::move(cb), TraceContext{}));
  // Intentionally verifying `Add` does not consume `cb` on handle collision.
  EXPECT_NE(cb, nullptr);  // NOLINT(bugprone-use-after-move)

  const Handle handle2(kHandle.value() + 1);
  ASSERT_TRUE(rt_.Add(handle2, util::MonoNowUs(),
                      std::move(cb),  // NOLINT(bugprone-use-after-move)
                      TraceContext{}));
  EXPECT_TRUE(rt_.Fail(handle2, Status::kFailure));
  EXPECT_TRUE(called);
}
TEST_F(RequestTrackerTest, UpdateIgnoresInvalidReqIdAndOutOfRangeIndex) {
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), /*on_complete=*/nullptr,
                      TraceContext{}));
  const std::vector<RequestInfo> reqs = {
      RequestInfo{.reqid = kReqId,
                  .nchunks = 2,
                  .raddr = addr_t(0x1000),
                  .total_len = 1024,
                  .op = Op::kWrite,
                  .recipe = Recipe{.type = RecipeType::kContiguous,
                                   .params = {}}},
  };
  ASSERT_TRUE(rt_.AddInitiatorReqs(kHandle, reqs));

  // Unknown reqid and out-of-range chunk index must be safely ignored.
  rt_.Update(kHandle, ReqId(999), chunk_t(0), /*worker_id=*/0);
  rt_.Update(kHandle, kReqId, chunk_t(2), /*worker_id=*/0);
  EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);
}

TEST_F(RequestTrackerTest, FailMatchesPeerKeyedEntry) {
  const Endpoint peer = Endpoint::Create("127.0.0.1:12345");
  const std::vector<RequestInfo> reqs = {
      RequestInfo{.reqid = kReqId,
                  .nchunks = 1,
                  .raddr = addr_t(0x1000),
                  .total_len = 64,
                  .op = Op::kWrite,
                  .recipe = Recipe{.type = RecipeType::kContiguous,
                                   .params = {}}},
  };
  ASSERT_TRUE(rt_.Add(kHandle, reqs, /*start_us=*/0, {}, peer));
  EXPECT_FALSE(rt_.Fail(kHandle, Status::kFailure));
  EXPECT_TRUE(rt_.Fail(kHandle, Status::kFailure, peer));
  EXPECT_EQ(rt_.Check(kHandle, peer), Status::kFailure);
}

TEST_F(RequestTrackerTest, GetChunkAddrTrackerSurvivesPostRemoval) {
  Byte buf[256] = {};
  ASSERT_TRUE(rt_.Add(kHandle, util::MonoNowUs(), [](Status) {},
                      TraceContext{}));
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 2,
       .raddr = addr_t(reinterpret_cast<uintptr_t>(buf)),
       .total_len = sizeof(buf),
       .op = Op::kRead,
       .recipe = {.type = RecipeType::kContiguous}},
  };
  ASSERT_TRUE(rt_.AddInitiatorReqs(kHandle, reqs));

  std::shared_ptr<ChunkTracker> tracker;
  EXPECT_EQ(rt_.GetChunkAddr(kHandle, kReqId, 0, 128, Endpoint{}, &tracker),
            buf);
  ASSERT_NE(tracker, nullptr);

  // Erasing the PostTracker (e.g. via Fail on another worker thread) must not
  // invalidate the ChunkTracker handle already returned to the caller.
  EXPECT_TRUE(rt_.Fail(kHandle, Status::kFailure));
  EXPECT_EQ(rt_.Check(kHandle), Status::kNotFound);

  EXPECT_EQ(tracker->Acquire(chunk_t(0)), ChunkTracker::ChunkStatus::kEmpty);
  EXPECT_FALSE(tracker->Release(chunk_t(0), /*success=*/true));
  EXPECT_EQ(tracker->Acquire(chunk_t(1)), ChunkTracker::ChunkStatus::kEmpty);
  EXPECT_TRUE(tracker->Release(chunk_t(1), /*success=*/true));
}

TEST_F(RequestTrackerTest, InitiatorFallbackRejectsUnrelatedPeer) {
  Byte buf[256] = {};
  const Endpoint peer_a = Endpoint::Create("10.0.0.1:5000");
  const Endpoint peer_b = Endpoint::Create("10.0.0.2:5000");
  ASSERT_TRUE(peer_a.HasNonzeroIpPort());
  ASSERT_TRUE(peer_b.HasNonzeroIpPort());

  Status completed_status = Status::kInProgress;
  ASSERT_TRUE(rt_.Add(
      kHandle, util::MonoNowUs(),
      [&](Status s) { completed_status = s; }, TraceContext{}));
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = addr_t(reinterpret_cast<uintptr_t>(buf)),
       .total_len = sizeof(buf),
       .op = Op::kRead,
       .recipe = {.type = RecipeType::kContiguous}},
  };
  ASSERT_TRUE(rt_.AddInitiatorReqs(kHandle, reqs, peer_a));

  // Unrelated peer must not match the initiator entry via fallback.
  std::shared_ptr<ChunkTracker> tracker;
  EXPECT_EQ(rt_.GetChunkAddr(kHandle, kReqId, 0, 128, peer_b, &tracker),
            nullptr);
  EXPECT_EQ(tracker, nullptr);
  rt_.OnReqComplete(kHandle, peer_b);
  EXPECT_EQ(completed_status, Status::kInProgress);

  // Expected peer matches and completes the initiator entry.
  EXPECT_EQ(rt_.GetChunkAddr(kHandle, kReqId, 0, 128, peer_a, &tracker), buf);
  ASSERT_NE(tracker, nullptr);
  rt_.OnReqComplete(kHandle, peer_a);
  EXPECT_EQ(completed_status, Status::kSuccess);
}

TEST_F(RequestTrackerTest, RejectsMixedOpAndDuplicateReqIdBeforeResolve) {
  int resolve_calls = 0;
  RequestTracker rt(metrics_, tracer_, /*recv_post_callback=*/nullptr,
                    [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
                      ++resolve_calls;
                      return absl::MakeSpan(
                          reinterpret_cast<Byte*>(kBufferBaseAddr.value()),
                          4096);
                    });

  const Endpoint peer = Endpoint::Create("10.0.0.1:5000");
  const RequestInfo mixed_reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = addr_t(0),
       .total_len = 64,
       .op = Op::kRead,
       .recipe = {.type = RecipeType::kContiguous}},
      {.reqid = kReqId2,
       .nchunks = 1,
       .raddr = addr_t(0),
       .total_len = 64,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };
  EXPECT_FALSE(rt.Add(kHandle, mixed_reqs, util::MonoNowUs(), {}, peer));
  EXPECT_EQ(resolve_calls, 0);
  EXPECT_EQ(rt.Check(kHandle, peer), Status::kNotFound);

  const RequestInfo dup_reqid_reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = addr_t(0),
       .total_len = 64,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = addr_t(0),
       .total_len = 64,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };
  EXPECT_FALSE(rt.Add(kHandle, dup_reqid_reqs, util::MonoNowUs(), {}, peer));
  EXPECT_EQ(resolve_calls, 0);
  EXPECT_EQ(rt.Check(kHandle, peer), Status::kNotFound);
}

TEST_F(RequestTrackerTest, FailIncrementsErrorCounterOnceBeforeCallback) {
  uint64_t errors_in_callback = 0;
  ASSERT_TRUE(rt_.Add(
      kHandle, util::MonoNowUs(),
      [&](Status s) {
        EXPECT_EQ(s, Status::kFailure);
        errors_in_callback = metrics_.write.errors.Value();
      },
      TraceContext{}));

  EXPECT_TRUE(rt_.Fail(kHandle, Status::kFailure, {}, &metrics_.write.errors));
  EXPECT_EQ(errors_in_callback, 1);
  EXPECT_EQ(metrics_.write.errors.Value(), 1);

  // Repeated failures on an already-failed entry must not double-count.
  EXPECT_FALSE(rt_.Fail(kHandle, Status::kFailure, {}, &metrics_.write.errors));
  EXPECT_EQ(metrics_.write.errors.Value(), 1);

  // Polling handles also increment once across repeated failure calls.
  const Handle poll_handle(kHandle.value() + 1);
  ASSERT_TRUE(rt_.Add(poll_handle, util::MonoNowUs(), nullptr, TraceContext{}));
  EXPECT_TRUE(
      rt_.Fail(poll_handle, Status::kFailure, {}, &metrics_.write.errors));
  EXPECT_FALSE(
      rt_.Fail(poll_handle, Status::kFailure, {}, &metrics_.write.errors));
  EXPECT_EQ(metrics_.write.errors.Value(), 2);
}

TEST_F(RequestTrackerTest, FindChunkTrackerSurvivesPostRemoval) {
  Byte buf[256] = {};
  const Endpoint peer = Endpoint::Create("10.0.0.1:5000");
  RequestTracker rt(metrics_, tracer_, /*recv_post_callback=*/nullptr,
                    [&](const Metadata&, const Metadata&) {
                      return absl::MakeSpan(buf, sizeof(buf));
                    });
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 2,
       .raddr = addr_t(0),
       .total_len = sizeof(buf),
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };
  ASSERT_TRUE(rt.Add(kHandle, reqs, util::MonoNowUs(), {}, peer));

  const RequestTracker::ChunkTarget target =
      rt.FindChunk(kHandle, kReqId, 0, 128, peer);
  ASSERT_EQ(target.dst, buf);
  ASSERT_NE(target.tracker, nullptr);

  rt.Remove(kHandle, peer);
  EXPECT_EQ(rt.Check(kHandle, peer), Status::kNotFound);

  EXPECT_EQ(target.tracker->Acquire(chunk_t(0)),
            ChunkTracker::ChunkStatus::kEmpty);
  EXPECT_FALSE(target.tracker->Release(chunk_t(0), /*success=*/true));
}

TEST_F(RequestTrackerTest, PinDefersFailUntilUnpin) {
  Status callback_status = Status::kInProgress;
  int callback_calls = 0;
  ASSERT_TRUE(rt_.Add(
      kHandle, util::MonoNowUs(),
      [&](Status s) {
        callback_status = s;
        ++callback_calls;
      },
      TraceContext{}));

  rt_.Pin(kHandle);
  EXPECT_TRUE(rt_.Fail(kHandle, Status::kFailure, {}, &metrics_.write.errors));
  EXPECT_FALSE(rt_.Fail(kHandle, Status::kFailure, {}, &metrics_.write.errors));
  EXPECT_EQ(metrics_.write.errors.Value(), 1);
  EXPECT_EQ(callback_calls, 0);
  EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);

  rt_.Unpin(kHandle);
  EXPECT_EQ(callback_calls, 1);
  EXPECT_EQ(callback_status, Status::kFailure);
  EXPECT_EQ(rt_.Check(kHandle), Status::kNotFound);

  // Polled entry also stays in progress until unpinned.
  const Handle poll_handle(kHandle.value() + 1);
  ASSERT_TRUE(rt_.Add(poll_handle, util::MonoNowUs(), nullptr, TraceContext{}));
  rt_.Pin(poll_handle);
  EXPECT_TRUE(
      rt_.Fail(poll_handle, Status::kFailure, {}, &metrics_.write.errors));
  EXPECT_EQ(rt_.Check(poll_handle), Status::kInProgress);

  rt_.Unpin(poll_handle);
  EXPECT_EQ(rt_.Check(poll_handle), Status::kFailure);
  EXPECT_EQ(metrics_.write.errors.Value(), 2);
}

TEST_F(RequestTrackerTest, PinDefersCompletionUntilUnpin) {
  Status callback_status = Status::kInProgress;
  int callback_calls = 0;
  ASSERT_TRUE(rt_.Add(
      kHandle, util::MonoNowUs(),
      [&](Status s) {
        callback_status = s;
        ++callback_calls;
      },
      TraceContext{}));
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = addr_t(0x1000),
       .total_len = 64,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };
  ASSERT_TRUE(rt_.AddInitiatorReqs(kHandle, reqs));

  rt_.Pin(kHandle);
  rt_.Update(kHandle, kReqId, chunk_t(0), /*worker_id=*/0);
  EXPECT_EQ(callback_calls, 0);
  EXPECT_EQ(rt_.Check(kHandle), Status::kInProgress);
  // Late failure after all chunks were acknowledged must not override success.
  EXPECT_FALSE(rt_.Fail(kHandle, Status::kFailure, {}, &metrics_.write.errors));
  EXPECT_EQ(metrics_.write.errors.Value(), 0);

  rt_.Unpin(kHandle);
  EXPECT_EQ(callback_calls, 1);
  EXPECT_EQ(callback_status, Status::kSuccess);
  EXPECT_EQ(rt_.Check(kHandle), Status::kNotFound);
}

TEST_F(RequestTrackerTest, FailFallsBackToInitiatorOnlyForMatchingPeer) {
  const Endpoint peer_a = Endpoint::Create("127.0.0.1:10001");
  const Endpoint peer_b = Endpoint::Create("127.0.0.1:10002");
  Status status = Status::kInProgress;
  ASSERT_TRUE(rt_.Add(
      kHandle, util::MonoNowUs(), [&](Status s) { status = s; },
      TraceContext{}));

  // Unbound entry (before AddInitiatorReqs) must not be failed via a peer key.
  EXPECT_FALSE(
      rt_.Fail(kHandle, Status::kFailure, peer_a, &metrics_.write.errors));

  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = addr_t(0x1000),
       .total_len = 64,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };
  ASSERT_TRUE(rt_.AddInitiatorReqs(kHandle, reqs, peer_a));

  // Wrong peer must not fail the initiator entry.
  EXPECT_FALSE(
      rt_.Fail(kHandle, Status::kFailure, peer_b, &metrics_.write.errors));
  EXPECT_EQ(status, Status::kInProgress);
  EXPECT_EQ(metrics_.write.errors.Value(), 0);

  // Matching peer fails the initiator entry and records the error once.
  EXPECT_TRUE(
      rt_.Fail(kHandle, Status::kFailure, peer_a, &metrics_.write.errors));
  EXPECT_EQ(status, Status::kFailure);
  EXPECT_EQ(metrics_.write.errors.Value(), 1);

  // Remote peer-keyed entries do not increment initiator error counters.
  const Handle remote_handle(kHandle.value() + 1);
  ASSERT_TRUE(rt_.Add(remote_handle, reqs, /*start_us=*/0, {}, peer_a));
  EXPECT_TRUE(
      rt_.Fail(remote_handle, Status::kFailure, peer_a, &metrics_.read.errors));
  EXPECT_EQ(metrics_.read.errors.Value(), 0);
}

TEST_F(RequestTrackerTest, WriteBytesRecordedBeforeCompletionCallback) {
  const Endpoint peer = Endpoint::Create("127.0.0.1:10001");
  const RequestInfo reqs[] = {
      {.reqid = kReqId,
       .nchunks = 1,
       .raddr = addr_t(0x1000),
       .total_len = 64,
       .op = Op::kWrite,
       .recipe = {.type = RecipeType::kContiguous}},
  };

  uint64_t bytes_at_callback = 0;
  ASSERT_TRUE(rt_.Add(
      kHandle, util::MonoNowUs(),
      [&](Status s) {
        EXPECT_EQ(s, Status::kSuccess);
        bytes_at_callback = metrics_.write.bytes.Value();
      },
      TraceContext{}));
  ASSERT_TRUE(rt_.AddInitiatorReqs(kHandle, reqs, peer));

  rt_.Update(kHandle, kReqId, chunk_t(0), /*worker_id=*/0);
  EXPECT_EQ(bytes_at_callback, 64);

  // Also verify the pinned completion path (Unpin).
  const Handle pinned_handle(kHandle.value() + 1);
  uint64_t bytes_at_unpin_callback = 0;
  ASSERT_TRUE(rt_.Add(
      pinned_handle, util::MonoNowUs(),
      [&](Status s) {
        EXPECT_EQ(s, Status::kSuccess);
        bytes_at_unpin_callback = metrics_.write.bytes.Value();
      },
      TraceContext{}));
  ASSERT_TRUE(rt_.AddInitiatorReqs(pinned_handle, reqs, peer));
  rt_.Pin(pinned_handle);
  rt_.Update(pinned_handle, kReqId, chunk_t(0), /*worker_id=*/0);
  EXPECT_EQ(metrics_.write.bytes.Value(), 64);
  rt_.Unpin(pinned_handle);
  EXPECT_EQ(bytes_at_unpin_callback, 128);

  // Duplicate ACKs on a polled handle must not double-count write bytes.
  const Handle polled_handle(kHandle.value() + 2);
  ASSERT_TRUE(rt_.Add(polled_handle, util::MonoNowUs(),
                      /*on_complete=*/nullptr, TraceContext{}));
  ASSERT_TRUE(rt_.AddInitiatorReqs(polled_handle, reqs, peer));
  rt_.Update(polled_handle, kReqId, chunk_t(0), /*worker_id=*/0);
  rt_.Update(polled_handle, kReqId, chunk_t(0), /*worker_id=*/0);
  EXPECT_EQ(metrics_.write.bytes.Value(), 192);
}

}  // namespace
}  // namespace peregrine::internal::testing
