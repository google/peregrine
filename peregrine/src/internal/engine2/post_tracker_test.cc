#include "peregrine/src/internal/engine2/post_tracker.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/notification.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_metrics.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_event.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/clock.h"

namespace peregrine::internal::engine2 {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::UnorderedElementsAre;

DataHeader MakeDataHeader(Handle handle, ReqId reqid, uint32_t index,
                          uint64_t byte_offset, uint32_t len) {
  DataHeader hdr = {};
  hdr.opcode = Opcode::kData;
  hdr.handle = handle;
  hdr.len = len;
  hdr.reqid = reqid;
  hdr.index = chunk_t(index);
  hdr.byte_offset = byte_offset;
  return hdr;
}

RequestInfo MakeReqInfo(ReqId reqid, Op op, uint64_t len, uint32_t nchunks,
                        Metadata meta = {}) {
  return RequestInfo{
      .reqid = reqid,
      .nchunks = nchunks,
      .raddr = addr_t(0),
      .total_len = len,
      .op = op,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
      .metadata = meta,
  };
}

class PostTrackerTest : public ::testing::Test {
 protected:
  PostTrackerTest()
      : peer_a_(Endpoint::Create("127.0.0.1:10001")),
        peer_b_(Endpoint::Create("127.0.0.1:10002")),
        tracer_(TraceConfig{.sample_every_n = 0}) {}

  PeerId peer_a_;
  PeerId peer_b_;
  EngineMetrics metrics_;
  TraceRecorder tracer_;
};

TEST_F(PostTrackerTest, InitiatorWriteCallbackDuplicateAckAndTracing) {
  PostTracker tracker(metrics_, tracer_);
  std::vector<Byte> buf1(kChunkSize + 64, 0x11);
  std::vector<Byte> buf2(128, 0x22);
  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf1.data(), .len = buf1.size()},
      {.op = Op::kWrite, .laddr = buf2.data(), .len = buf2.size()},
  };
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf1.size(), 2),
      MakeReqInfo(ReqId(2), Op::kWrite, buf2.size(), 1),
  };

  Status done_status = Status::kInProgress;
  int callbacks = 0;
  Handle handle = kInvalidHandle;
  absl::StatusOr<Status> poll_in_cb = Status::kInProgress;
  auto post = tracker.AddInitiator(
      peer_a_, reqs, infos,
      [&](Status s) {
        done_status = s;
        ++callbacks;
        poll_in_cb = tracker.Poll(handle);
      },
      util::MonoNowUs(), TraceContext(/*is_traced=*/true));
  ASSERT_THAT(post, IsOk());
  handle = (*post)->handle;
  tracker.Unpin(**post);  // Simulate TX submission completing.

  // Wrong peer ACK must be ignored.
  EXPECT_FALSE(tracker.AckTxChunk(
      peer_b_, MakeDataHeader(handle, ReqId(1), 0, 0, 0), /*worker_id=*/3));

  EXPECT_FALSE(tracker.AckTxChunk(
      peer_a_, MakeDataHeader(handle, ReqId(1), 0, 0, 0), /*worker_id=*/3));
  // Duplicate ACK is idempotent.
  EXPECT_FALSE(tracker.AckTxChunk(
      peer_a_, MakeDataHeader(handle, ReqId(1), 0, 0, 0), /*worker_id=*/3));
  EXPECT_FALSE(tracker.AckTxChunk(
      peer_a_, MakeDataHeader(handle, ReqId(1), 1, kChunkSize, 0),
      /*worker_id=*/3));
  EXPECT_EQ(callbacks, 0);

  EXPECT_TRUE(tracker.AckTxChunk(
      peer_a_, MakeDataHeader(handle, ReqId(2), 0, 0, 0), /*worker_id=*/3));
  EXPECT_EQ(callbacks, 1);
  EXPECT_EQ(done_status, Status::kSuccess);
  // Entry must already be evicted before on_complete runs.
  EXPECT_THAT(poll_in_cb, StatusIs(absl::StatusCode::kNotFound));

  TransportMetrics snap;
  metrics_.Snapshot(snap);
  EXPECT_EQ(snap.write.e2e_latency_us.Count(), 1);
  EXPECT_EQ(snap.write.errors, 0);

  const std::vector<TraceEvent> events = tracer_.Buffer().Snapshot();
  std::vector<TraceStage> stages;
  for (const TraceEvent& ev : events) {
    EXPECT_EQ(ev.handle, handle.value());
    EXPECT_EQ(ev.worker_id, 3);
    stages.push_back(ev.stage);
  }
  EXPECT_THAT(stages,
              ElementsAre(TraceStage::kRequestDone, TraceStage::kRequestDone,
                          TraceStage::kAllRequestsDone,
                          TraceStage::kCallbackDone));
}

TEST_F(PostTrackerTest, PolledWriteWaitsForTxUnpinBeforeCompleting) {
  PostTracker tracker(metrics_, tracer_);
  std::vector<Byte> buf(256, 0x33);
  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf.data(), .len = buf.size()}};
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};

  auto post =
      tracker.AddInitiator(peer_a_, reqs, infos, /*on_complete=*/nullptr,
                           util::MonoNowUs(), TraceContext{});
  ASSERT_THAT(post, IsOk());
  const Handle h = (*post)->handle;

  // Pre-pinned by AddInitiator: Poll must stay in progress until Unpin.
  EXPECT_TRUE(tracker.AckTxChunk(peer_a_, MakeDataHeader(h, ReqId(1), 0, 0, 0),
                                 /*worker_id=*/1));
  EXPECT_THAT(tracker.Poll(h), IsOkAndHolds(Status::kInProgress));

  // Late failure after completion must not overwrite success.
  EXPECT_FALSE(tracker.Fail(peer_a_, h, /*is_initiator=*/true));
  EXPECT_EQ(metrics_.write.errors.Value(), 0);

  tracker.Unpin(**post);
  EXPECT_THAT(tracker.Poll(h), IsOkAndHolds(Status::kSuccess));
  EXPECT_THAT(tracker.Poll(h), StatusIs(absl::StatusCode::kNotFound));

  // Deferred callback on Unpin must still record kCallbackDone for traced
  // writes.
  Status cb_status = Status::kInProgress;
  auto traced = tracker.AddInitiator(
      peer_a_, reqs, infos, [&](Status s) { cb_status = s; }, util::MonoNowUs(),
      TraceContext(/*is_traced=*/true));
  ASSERT_THAT(traced, IsOk());
  EXPECT_TRUE(tracker.AckTxChunk(
      peer_a_, MakeDataHeader((*traced)->handle, ReqId(1), 0, 0, 0),
      /*worker_id=*/4));
  EXPECT_EQ(cb_status, Status::kInProgress);
  tracker.Unpin(**traced);
  EXPECT_EQ(cb_status, Status::kSuccess);
  const std::vector<TraceEvent> events = tracer_.Buffer().Snapshot();
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back().stage, TraceStage::kCallbackDone);
  EXPECT_EQ(events.back().worker_id, 4);
}

TEST_F(PostTrackerTest, InitiatorReadRxLifecycleAbortAndBounds) {
  PostTracker tracker(metrics_, tracer_);
  std::vector<Byte> dst(kChunkSize + 128, 0);
  const std::vector<Request> reqs = {
      {.op = Op::kRead, .laddr = dst.data(), .len = dst.size()}};
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kRead, dst.size(), 2)};

  Status done_status = Status::kInProgress;
  auto post = tracker.AddInitiator(
      peer_a_, reqs, infos, [&](Status s) { done_status = s; },
      util::MonoNowUs(), TraceContext{});
  ASSERT_THAT(post, IsOk());
  const Handle h = (*post)->handle;
  tracker.Unpin(**post);

  std::shared_ptr<PostTracker::PostState> acquired;
  Byte* ptr = nullptr;
  // Wrong peer, OOB, and truncated chunks rejected.
  EXPECT_EQ(tracker.AcquireRxChunk(
                peer_b_, MakeDataHeader(h, ReqId(1), 0, 0, kChunkSize),
                &acquired, &ptr),
            PostTracker::ChunkState::kInvalid);
  EXPECT_EQ(tracker.AcquireRxChunk(
                peer_a_, MakeDataHeader(h, ReqId(1), 1, kChunkSize, 256),
                &acquired, &ptr),
            PostTracker::ChunkState::kInvalid);
  EXPECT_EQ(
      tracker.AcquireRxChunk(peer_a_, MakeDataHeader(h, ReqId(1), 0, 0, 16),
                             &acquired, &ptr),
      PostTracker::ChunkState::kInvalid);

  // Acquire chunk 0, verify duplicate sees kBusy, abort rolls back to kEmpty.
  const DataHeader c0 = MakeDataHeader(h, ReqId(1), 0, 0, kChunkSize);
  EXPECT_EQ(tracker.AcquireRxChunk(peer_a_, c0, &acquired, &ptr),
            PostTracker::ChunkState::kEmpty);
  EXPECT_EQ(ptr, dst.data());
  EXPECT_EQ(tracker.AcquireRxChunk(peer_a_, c0, &acquired, &ptr),
            PostTracker::ChunkState::kBusy);
  tracker.ReleaseRxChunk(c0, *post, /*success=*/false);

  // Re-acquire and complete chunk 0, verify duplicate sees kDone.
  EXPECT_EQ(tracker.AcquireRxChunk(peer_a_, c0, &acquired, &ptr),
            PostTracker::ChunkState::kEmpty);
  tracker.ReleaseRxChunk(c0, acquired, /*success=*/true);
  EXPECT_EQ(tracker.AcquireRxChunk(peer_a_, c0, &acquired, &ptr),
            PostTracker::ChunkState::kDone);
  EXPECT_EQ(done_status, Status::kInProgress);

  // Complete chunk 1 -> fires callback and records read latency.
  const DataHeader c1 = MakeDataHeader(h, ReqId(1), 1, kChunkSize, 128);
  EXPECT_EQ(tracker.AcquireRxChunk(peer_a_, c1, &acquired, &ptr),
            PostTracker::ChunkState::kEmpty);
  EXPECT_EQ(ptr, dst.data() + kChunkSize);
  tracker.ReleaseRxChunk(c1, acquired, /*success=*/true);

  EXPECT_EQ(done_status, Status::kSuccess);
  EXPECT_THAT(tracker.Poll(h), StatusIs(absl::StatusCode::kNotFound));
  TransportMetrics snap;
  metrics_.Snapshot(snap);
  EXPECT_EQ(snap.read.e2e_latency_us.Count(), 1);
  EXPECT_EQ(snap.recv_post_latency_us.Count(), 0);
}

TEST_F(PostTrackerTest, ResponderWriteIdempotentAndResolutionFailureDedup) {
  std::vector<Byte> dst(512, 0);
  int resolve_calls = 0;
  std::vector<Status> recv_statuses;
  bool allow_resolve = true;
  PostTracker tracker(
      metrics_, tracer_,
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_statuses.push_back(s);
      },
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        ++resolve_calls;
        return allow_resolve ? absl::MakeSpan(dst) : absl::Span<Byte>{};
      });

  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, dst.size(), 1)};
  ASSERT_TRUE(
      tracker.AddResponder(peer_a_, Handle(10), infos, {}, util::MonoNowUs()));
  // Duplicate PostInfo on another channel is idempotent (no second resolve).
  ASSERT_TRUE(
      tracker.AddResponder(peer_a_, Handle(10), infos, {}, util::MonoNowUs()));
  EXPECT_EQ(resolve_calls, 1);

  std::shared_ptr<PostTracker::PostState> post;
  Byte* ptr = nullptr;
  const DataHeader c0 = MakeDataHeader(Handle(10), ReqId(1), 0, 0,
                                       static_cast<uint32_t>(dst.size()));
  ASSERT_EQ(tracker.AcquireRxChunk(peer_a_, c0, &post, &ptr),
            PostTracker::ChunkState::kEmpty);
  EXPECT_EQ(ptr, dst.data());
  tracker.ReleaseRxChunk(c0, post, /*success=*/true);
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kSuccess));

  TransportMetrics snap;
  metrics_.Snapshot(snap);
  EXPECT_EQ(snap.recv_post_latency_us.Count(), 1);

  // Resolution failure notifies once and deduplicates duplicate PostInfo
  // frames.
  allow_resolve = false;
  resolve_calls = 0;
  recv_statuses.clear();
  EXPECT_FALSE(
      tracker.AddResponder(peer_a_, Handle(11), infos, {}, util::MonoNowUs()));
  EXPECT_FALSE(
      tracker.AddResponder(peer_a_, Handle(11), infos, {}, util::MonoNowUs()));
  EXPECT_EQ(resolve_calls, 1);
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kFailure));
  // Malformed PostInfo with duplicate reqids is rejected before invoking
  // resolve_cb_ or recv_cb_.
  resolve_calls = 0;
  recv_statuses.clear();
  const std::vector<RequestInfo> dup_reqid = {
      MakeReqInfo(ReqId(7), Op::kWrite, dst.size(), 1),
      MakeReqInfo(ReqId(7), Op::kWrite, dst.size(), 1),
  };
  EXPECT_FALSE(tracker.AddResponder(peer_a_, Handle(12), dup_reqid, {},
                                    util::MonoNowUs()));
  EXPECT_EQ(resolve_calls, 0);
  EXPECT_TRUE(recv_statuses.empty());
}

TEST_F(PostTrackerTest, ResponderReadsIsolatedFromPeersAndLocalPoll) {
  std::vector<Byte> src(256, 0x5A);
  std::vector<Byte> local_dst(256, 0);
  std::vector<Status> recv_statuses;
  std::vector<PeerId> read_peers;
  std::vector<std::shared_ptr<PostTracker::PostState>> read_posts;

  PostTracker tracker(
      metrics_, tracer_,
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_statuses.push_back(s);
      },
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(src);
      },
      [&](const PeerId& peer, std::shared_ptr<PostTracker::PostState> post,
          std::vector<Request>, std::vector<RequestInfo>) {
        read_peers.push_back(peer);
        read_posts.push_back(std::move(post));
      });

  // Register a local polled read and reuse its handle on both remote peers.
  const std::vector<Request> local_reqs = {
      {.op = Op::kRead, .laddr = local_dst.data(), .len = local_dst.size()}};
  const std::vector<RequestInfo> local_infos = {
      MakeReqInfo(ReqId(1), Op::kRead, local_dst.size(), 1)};
  auto local_post = tracker.AddInitiator(
      peer_a_, local_reqs, local_infos, /*on_complete=*/nullptr,
      util::MonoNowUs(), TraceContext{});
  ASSERT_THAT(local_post, IsOk());
  const Handle local_h = (*local_post)->handle;
  ASSERT_NE(local_h, kInvalidHandle);

  // Two remote peers ALSO send Op::kRead with `local_h`: no collision and no
  // shadowing of Poll(local_h).
  const std::vector<RequestInfo> remote_read = {
      MakeReqInfo(ReqId(1), Op::kRead, src.size(), 1)};
  ASSERT_TRUE(tracker.AddResponder(peer_a_, local_h, remote_read, {}, 0));
  ASSERT_TRUE(tracker.AddResponder(peer_b_, local_h, remote_read, {}, 0));
  ASSERT_EQ(read_posts.size(), 2);
  EXPECT_THAT(read_peers, UnorderedElementsAre(peer_a_, peer_b_));

  // Complete both responder reads via ACKs; callbacks wait for each responder
  // read's pre-acquired TX pin to drop, and local polled read stays untouched.
  EXPECT_TRUE(tracker.AckTxChunk(
      peer_a_, MakeDataHeader(local_h, ReqId(1), 0, 0, 0), /*worker_id=*/1));
  EXPECT_TRUE(tracker.AckTxChunk(
      peer_b_, MakeDataHeader(local_h, ReqId(1), 0, 0, 0), /*worker_id=*/1));
  EXPECT_TRUE(recv_statuses.empty());
  for (const auto& rp : read_posts) {
    tracker.Unpin(*rp);
  }
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kSuccess, Status::kSuccess));
  EXPECT_THAT(tracker.Poll(local_h), IsOkAndHolds(Status::kInProgress));
  tracker.Unpin(**local_post);

  // Responder read chunk-count mismatch returns false without invoking
  // recv_cb_ or queuing a reply.
  const std::vector<RequestInfo> bad_read = {
      MakeReqInfo(ReqId(1), Op::kRead, src.size(), 3)};
  EXPECT_FALSE(tracker.AddResponder(peer_a_, Handle(2), bad_read, {}, 0));
  EXPECT_EQ(recv_statuses.size(), 2);
  EXPECT_EQ(read_posts.size(), 2);
}

TEST_F(PostTrackerTest, FailEnforcesPeerBindingAndDefersUntilAllRxPinsDrop) {
  std::vector<Byte> dst(2 * kChunkSize, 0);
  std::vector<Byte> src(256, 0x44);
  Status recv_status = Status::kInProgress;
  std::shared_ptr<PostTracker::PostState> resp_post;
  PostTracker tracker(
      metrics_, tracer_,
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_status = s;
      },
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(src);
      },
      [&](const PeerId&, std::shared_ptr<PostTracker::PostState> p,
          std::vector<Request>, std::vector<RequestInfo>) {
        resp_post = std::move(p);
      });

  const std::vector<Request> reqs = {
      {.op = Op::kRead, .laddr = dst.data(), .len = dst.size()}};
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kRead, dst.size(), 2)};
  Status read_status = Status::kInProgress;
  int read_callbacks = 0;
  uint64_t errors_in_cb = 0;
  auto post = tracker.AddInitiator(
      peer_a_, reqs, infos,
      [&](Status s) {
        read_status = s;
        ++read_callbacks;
        errors_in_cb = metrics_.read.errors.Value();
      },
      util::MonoNowUs(), TraceContext{});
  ASSERT_THAT(post, IsOk());
  const Handle h = (*post)->handle;
  tracker.Unpin(**post);

  // Also register a responder read with the exact same (peer_a_, h).
  const std::vector<RequestInfo> resp_read = {
      MakeReqInfo(ReqId(1), Op::kRead, src.size(), 1)};
  ASSERT_TRUE(tracker.AddResponder(peer_a_, h, resp_read, {}, 0));
  ASSERT_NE(resp_post, nullptr);

  // Failing the responder post defers recv_cb_ until its TX pin drops, and
  // must not fail the initiator read or bump initiator error counters.
  EXPECT_TRUE(tracker.Fail(peer_a_, h, /*is_initiator=*/false));
  EXPECT_EQ(recv_status, Status::kInProgress);
  tracker.Unpin(*resp_post);
  EXPECT_EQ(recv_status, Status::kFailure);
  EXPECT_EQ(read_callbacks, 0);
  EXPECT_EQ(metrics_.write.errors.Value(), 0);
  EXPECT_EQ(metrics_.read.errors.Value(), 0);

  // Wrong peer cannot fail initiator read.
  EXPECT_FALSE(tracker.Fail(peer_b_, h, /*is_initiator=*/true));
  EXPECT_EQ(metrics_.read.errors.Value(), 0);

  // Acquire two concurrent RX chunks (simulating 2 sockets mid-Readv).
  std::shared_ptr<PostTracker::PostState> p0;
  std::shared_ptr<PostTracker::PostState> p1;
  Byte* d0 = nullptr;
  Byte* d1 = nullptr;
  const DataHeader c0 = MakeDataHeader(h, ReqId(1), 0, 0, kChunkSize);
  const DataHeader c1 = MakeDataHeader(h, ReqId(1), 1, kChunkSize, kChunkSize);
  ASSERT_EQ(tracker.AcquireRxChunk(peer_a_, c0, &p0, &d0),
            PostTracker::ChunkState::kEmpty);
  ASSERT_EQ(tracker.AcquireRxChunk(peer_a_, c1, &p1, &d1),
            PostTracker::ChunkState::kEmpty);

  // Failure arrives while both sockets hold RX pins: error counter increments
  // immediately, callback must be deferred until BOTH pins drop.
  EXPECT_TRUE(tracker.Fail(peer_a_, h, /*is_initiator=*/true));
  EXPECT_EQ(metrics_.read.errors.Value(), 1);
  EXPECT_EQ(read_callbacks, 0);

  // Releasing chunk 0 still leaves chunk 1 pinned.
  tracker.ReleaseRxChunk(c0, p0, /*success=*/true);
  EXPECT_EQ(read_callbacks, 0);

  // Releasing chunk 1 drops active_pins to 0 -> fires deferred kFailure.
  tracker.ReleaseRxChunk(c1, p1, /*success=*/false);
  EXPECT_EQ(read_callbacks, 1);
  EXPECT_EQ(read_status, Status::kFailure);
  EXPECT_EQ(errors_in_cb, 1);
}

TEST_F(PostTrackerTest, ConcurrentRxChunksAndFailNeverWriteAfterCallback) {
  PostTracker tracker(metrics_, tracer_);
  constexpr int kNumPosts = 16;
  constexpr uint32_t kChunksPerPost = 4;

  for (int iter = 0; iter < kNumPosts; ++iter) {
    auto buf =
        std::make_unique<std::vector<Byte>>(kChunksPerPost * kChunkSize, 0);
    std::atomic<bool> freed{false};
    std::atomic<int> callbacks{0};
    absl::Notification done;

    const std::vector<Request> reqs = {
        {.op = Op::kRead, .laddr = buf->data(), .len = buf->size()}};
    const std::vector<RequestInfo> infos = {
        MakeReqInfo(ReqId(1), Op::kRead, buf->size(), kChunksPerPost)};
    auto post = tracker.AddInitiator(
        peer_a_, reqs, infos,
        [&](Status) {
          freed.store(true, std::memory_order_release);
          buf.reset();
          callbacks.fetch_add(1, std::memory_order_relaxed);
          done.Notify();
        },
        util::MonoNowUs(), TraceContext{});
    ASSERT_THAT(post, IsOk());
    const Handle h = (*post)->handle;
    tracker.Unpin(**post);

    std::vector<std::thread> workers;
    workers.reserve(4);
    for (uint32_t w = 0; w < 4; ++w) {
      workers.emplace_back([&, w]() {
        for (uint32_t c = w; c < kChunksPerPost; c += 4) {
          std::shared_ptr<PostTracker::PostState> p;
          Byte* dst = nullptr;
          const DataHeader hdr = MakeDataHeader(
              h, ReqId(1), c, uint64_t{c} * kChunkSize, kChunkSize);
          if (tracker.AcquireRxChunk(peer_a_, hdr, &p, &dst) ==
              PostTracker::ChunkState::kEmpty) {
            EXPECT_FALSE(freed.load(std::memory_order_acquire));
            dst[0] = static_cast<Byte>(c);
            tracker.ReleaseRxChunk(hdr, p, /*success=*/true);
          }
        }
      });
    }
    std::thread failer([&]() {
      if (iter % 2 == 0) {
        tracker.Fail(peer_a_, h, /*is_initiator=*/true);
      }
    });
    for (std::thread& t : workers) t.join();
    failer.join();

    done.WaitForNotification();
    EXPECT_EQ(callbacks.load(), 1);
  }
}

TEST_F(PostTrackerTest,
       PollRejectsCallbackPostsAndCrossRoleFallbackResolvesCollisions) {
  std::vector<Byte> buf(256, 0x11);
  std::vector<Status> recv_statuses;
  std::shared_ptr<PostTracker::PostState> resp_read_post;
  PostTracker tracker(
      metrics_, tracer_,
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_statuses.push_back(s);
      },
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(buf);
      },
      [&](const PeerId&, std::shared_ptr<PostTracker::PostState> p,
          std::vector<Request>, std::vector<RequestInfo>) {
        resp_read_post = std::move(p);
      });

  // AddInitiator rejects null write buffers.
  const std::vector<Request> null_write = {
      {.op = Op::kWrite, .laddr = nullptr, .len = buf.size()}};
  const std::vector<RequestInfo> write_infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};
  EXPECT_THAT(
      tracker.AddInitiator(peer_a_, null_write, write_infos, nullptr, 0, {}),
      StatusIs(absl::StatusCode::kInvalidArgument));

  // Poll returns kNotFound for callback-driven posts even while in progress.
  const std::vector<Request> valid_write = {
      {.op = Op::kWrite, .laddr = buf.data(), .len = buf.size()}};
  auto cb_post = tracker.AddInitiator(
      peer_a_, valid_write, write_infos, [](Status) {}, 0, {});
  ASSERT_THAT(cb_post, IsOk());
  EXPECT_THAT(tracker.Poll((*cb_post)->handle),
              StatusIs(absl::StatusCode::kNotFound));
  tracker.Unpin(**cb_post);
  EXPECT_TRUE(tracker.Fail(peer_a_, (*cb_post)->handle, /*is_initiator=*/true));

  // Complete a polled initiator write without reaping it, then register a
  // responder read from the same peer with the same handle: AckTxChunk must
  // fall back past the terminal polled write and complete the responder read.
  auto polled_write = tracker.AddInitiator(peer_a_, valid_write, write_infos,
                                           nullptr, 0, {});
  ASSERT_THAT(polled_write, IsOk());
  const Handle h = (*polled_write)->handle;
  tracker.Unpin(**polled_write);
  EXPECT_TRUE(tracker.AckTxChunk(
      peer_a_, MakeDataHeader(h, ReqId(1), 0, 0, 0), /*worker_id=*/1));

  const std::vector<RequestInfo> resp_read = {
      MakeReqInfo(ReqId(1), Op::kRead, buf.size(), 1)};
  ASSERT_TRUE(tracker.AddResponder(peer_a_, h, resp_read, {}, 0));
  ASSERT_NE(resp_read_post, nullptr);
  EXPECT_TRUE(tracker.AckTxChunk(
      peer_a_, MakeDataHeader(h, ReqId(1), 0, 0, 0), /*worker_id=*/1));
  tracker.Unpin(*resp_read_post);
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kSuccess));
  EXPECT_THAT(tracker.Poll(h), IsOkAndHolds(Status::kSuccess));

  // Concurrent AckTxChunk and Unpin must always record latency and evict
  // before on_complete observes Status::kSuccess.
  for (uint64_t i = 0; i < 32; ++i) {
    absl::Notification done;
    uint64_t latency_count_in_cb = 0;
    const uint64_t expected_count = i + 1;
    auto p = tracker.AddInitiator(
        peer_a_, valid_write, write_infos,
        [&](Status s) {
          EXPECT_EQ(s, Status::kSuccess);
          TransportMetrics snap;
          metrics_.Snapshot(snap);
          latency_count_in_cb = snap.write.e2e_latency_us.Count();
          done.Notify();
        },
        util::MonoNowUs(), TraceContext(/*is_traced=*/true));
    ASSERT_THAT(p, IsOk());
    const Handle wh = (*p)->handle;
    std::thread unpinner([&]() { tracker.Unpin(**p); });
    std::thread acker([&]() {
      EXPECT_TRUE(tracker.AckTxChunk(
          peer_a_, MakeDataHeader(wh, ReqId(1), 0, 0, 0), /*worker_id=*/2));
    });
    unpinner.join();
    acker.join();
    done.WaitForNotification();
    EXPECT_EQ(latency_count_in_cb, expected_count);
  }
}

TEST_F(PostTrackerTest, LookupResponderTracksUnknownRegisteredAndFailed) {
  std::vector<Byte> buf(256, 0);
  bool allow_resolve = true;
  PostTracker tracker(
      metrics_, tracer_, /*recv_cb=*/nullptr,
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return allow_resolve ? absl::MakeSpan(buf) : absl::Span<Byte>();
      });

  const Handle ok_handle(101);
  const Handle fail_handle(102);
  EXPECT_EQ(tracker.LookupResponder(Endpoint(), ok_handle),
            PostTracker::ResponderStatus::kUnknown);
  EXPECT_EQ(tracker.LookupResponder(peer_a_, kInvalidHandle),
            PostTracker::ResponderStatus::kUnknown);
  EXPECT_EQ(tracker.LookupResponder(peer_a_, ok_handle),
            PostTracker::ResponderStatus::kUnknown);

  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};
  ASSERT_TRUE(tracker.AddResponder(peer_a_, ok_handle, infos, {}, 0));
  EXPECT_EQ(tracker.LookupResponder(peer_a_, ok_handle),
            PostTracker::ResponderStatus::kRegistered);
  EXPECT_EQ(tracker.LookupResponder(peer_b_, ok_handle),
            PostTracker::ResponderStatus::kUnknown);

  // Completing and evicting the post returns lookup to kUnknown.
  std::shared_ptr<PostTracker::PostState> post;
  Byte* dst = nullptr;
  const DataHeader chunk =
      MakeDataHeader(ok_handle, ReqId(1), 0, 0, buf.size());
  ASSERT_EQ(tracker.AcquireRxChunk(peer_a_, chunk, &post, &dst),
            PostTracker::ChunkState::kEmpty);
  tracker.ReleaseRxChunk(chunk, post, /*success=*/true);
  EXPECT_EQ(tracker.LookupResponder(peer_a_, ok_handle),
            PostTracker::ResponderStatus::kUnknown);

  // Resolve failure records kFailed.
  allow_resolve = false;
  EXPECT_FALSE(tracker.AddResponder(peer_a_, fail_handle, infos, {}, 0));
  EXPECT_EQ(tracker.LookupResponder(peer_a_, fail_handle),
            PostTracker::ResponderStatus::kFailed);
}

}  // namespace
}  // namespace peregrine::internal::engine2
