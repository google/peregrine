#include "peregrine/src/internal/engine/post_tracker.h"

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
#include "absl/synchronization/notification.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_metrics.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine/active_post.h"
#include "peregrine/src/internal/engine/post.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_event.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/util/clock.h"

namespace peregrine::internal::testing {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;

DataHeader MakeDataHeader(Handle handle, ReqId reqid, uint32_t index,
                          uint64_t byte_offset, uint32_t len,
                          Opcode opcode = Opcode::kData) {
  DataHeader hdr = {};
  hdr.opcode = opcode;
  hdr.handle = handle;
  hdr.len = len;
  hdr.reqid = reqid;
  hdr.index = chunk_t(index);
  hdr.byte_offset = byte_offset;
  return hdr;
}

DataHeader MakeReadDataHeader(Handle handle, ReqId reqid, uint32_t index,
                              uint64_t byte_offset, uint32_t len) {
  return MakeDataHeader(handle, reqid, index, byte_offset, len,
                        Opcode::kReadData);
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
  PostTracker tracker(peer_a_, metrics_, tracer_);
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
  const Handle handle(1);
  auto post = tracker.AddInitiator(
      handle, reqs, infos,
      [&](Status s) {
        done_status = s;
        ++callbacks;
      },
      util::MonoNowUs(), TraceContext(/*is_traced=*/true));
  ASSERT_THAT(post, IsOk());
  EXPECT_EQ((*post)->peer(), peer_a_);
  post->reset();  // Simulate TX submission completing.

  EXPECT_FALSE(tracker.AckTxChunk(MakeDataHeader(handle, ReqId(1), 0, 0, 0),
                                  /*worker_id=*/3));
  // Duplicate ACK is idempotent.
  EXPECT_FALSE(tracker.AckTxChunk(MakeDataHeader(handle, ReqId(1), 0, 0, 0),
                                  /*worker_id=*/3));
  EXPECT_FALSE(tracker.AckTxChunk(
      MakeDataHeader(handle, ReqId(1), 1, kChunkSize, 0), /*worker_id=*/3));
  EXPECT_EQ(callbacks, 0);

  EXPECT_TRUE(tracker.AckTxChunk(MakeDataHeader(handle, ReqId(2), 0, 0, 0),
                                 /*worker_id=*/3));
  EXPECT_EQ(callbacks, 1);
  EXPECT_EQ(done_status, Status::kSuccess);
  // Entry must already be evicted after completion.
  EXPECT_FALSE(tracker.Fail(handle, /*is_initiator=*/true));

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
                          TraceStage::kAllRequestsDone));
}

TEST_F(PostTrackerTest, WriteWaitsForTxRefDropBeforeCompleting) {
  PostTracker tracker(peer_a_, metrics_, tracer_);
  std::vector<Byte> buf(256, 0x33);
  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf.data(), .len = buf.size()}};
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};

  Status cb_status = Status::kInProgress;
  const Handle h(1);
  auto post = tracker.AddInitiator(
      h, reqs, infos, [&](Status s) { cb_status = s; }, util::MonoNowUs(),
      TraceContext{});
  ASSERT_THAT(post, IsOk());

  // Caller holds TX ref to `post`: callback must wait until dropped.
  EXPECT_TRUE(
      tracker.AckTxChunk(MakeDataHeader(h, ReqId(1), 0, 0, 0), /*worker_id=*/1));
  EXPECT_EQ(cb_status, Status::kInProgress);

  // Late failure after completion must not overwrite success.
  EXPECT_FALSE(tracker.Fail(h, /*is_initiator=*/true));
  EXPECT_EQ(metrics_.write.errors.Value(), 0);

  post->reset();
  EXPECT_EQ(cb_status, Status::kSuccess);
}

TEST_F(PostTrackerTest, InitiatorReadRxLifecycleAbortAndBounds) {
  PostTracker tracker(peer_a_, metrics_, tracer_);
  std::vector<Byte> dst(kChunkSize + 128, 0);
  const std::vector<Request> reqs = {
      {.op = Op::kRead, .laddr = dst.data(), .len = dst.size()}};
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kRead, dst.size(), 2)};

  Status done_status = Status::kInProgress;
  const Handle h(1);
  auto post = tracker.AddInitiator(
      h, reqs, infos, [&](Status s) { done_status = s; }, util::MonoNowUs(),
      TraceContext{});
  ASSERT_THAT(post, IsOk());
  post->reset();

  // Wrong opcode, OOB, and truncated chunks rejected.
  EXPECT_EQ(
      tracker.AcquireRxChunk(MakeDataHeader(h, ReqId(1), 0, 0, kChunkSize))
          .state,
      ChunkState::kInvalid);
  EXPECT_EQ(
      tracker
          .AcquireRxChunk(MakeReadDataHeader(h, ReqId(1), 1, kChunkSize, 256))
          .state,
      ChunkState::kInvalid);
  EXPECT_EQ(
      tracker.AcquireRxChunk(MakeReadDataHeader(h, ReqId(1), 0, 0, 16)).state,
      ChunkState::kInvalid);

  // Acquire chunk 0, verify duplicate sees kBusy, abort rolls back to kEmpty.
  const DataHeader c0 = MakeReadDataHeader(h, ReqId(1), 0, 0, kChunkSize);
  auto acq0 = tracker.AcquireRxChunk(c0);
  EXPECT_EQ(acq0.state, ChunkState::kEmpty);
  EXPECT_EQ(acq0.dst, dst.data());
  EXPECT_EQ(tracker.AcquireRxChunk(c0).state, ChunkState::kBusy);
  tracker.AbortRxChunk(c0, std::move(acq0.post));

  // Re-acquire and complete chunk 0, verify duplicate sees kDone.
  acq0 = tracker.AcquireRxChunk(c0);
  EXPECT_EQ(acq0.state, ChunkState::kEmpty);
  tracker.CompleteRxChunk(c0, std::move(acq0.post));
  EXPECT_EQ(tracker.AcquireRxChunk(c0).state, ChunkState::kDone);
  EXPECT_EQ(done_status, Status::kInProgress);

  // Complete chunk 1 -> fires callback and records read latency.
  const DataHeader c1 = MakeReadDataHeader(h, ReqId(1), 1, kChunkSize, 128);
  auto acq1 = tracker.AcquireRxChunk(c1);
  EXPECT_EQ(acq1.state, ChunkState::kEmpty);
  EXPECT_EQ(acq1.dst, dst.data() + kChunkSize);
  tracker.CompleteRxChunk(c1, std::move(acq1.post));

  EXPECT_EQ(done_status, Status::kSuccess);
  EXPECT_FALSE(tracker.Fail(h, /*is_initiator=*/true));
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
  RecvPostCallback recv_cb =
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_statuses.push_back(s);
      };
  ResolveAddrCallback resolve_cb =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    ++resolve_calls;
    return allow_resolve ? absl::MakeSpan(dst) : absl::Span<Byte>{};
  };
  PostTracker tracker(peer_a_, metrics_, tracer_, &recv_cb, &resolve_cb);

  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, dst.size(), 1)};
  ASSERT_THAT(tracker.AddResponder(Handle(10), infos, {}, util::MonoNowUs()),
              IsOk());
  // Duplicate PostInfo on another channel returns AlreadyExists without a
  // second resolve.
  EXPECT_THAT(tracker.AddResponder(Handle(10), infos, {}, util::MonoNowUs()),
              StatusIs(absl::StatusCode::kAlreadyExists));
  EXPECT_EQ(resolve_calls, 1);

  const DataHeader c0 = MakeDataHeader(Handle(10), ReqId(1), 0, 0,
                                       static_cast<uint32_t>(dst.size()));
  auto acq = tracker.AcquireRxChunk(c0);
  ASSERT_EQ(acq.state, ChunkState::kEmpty);
  EXPECT_EQ(acq.dst, dst.data());
  tracker.CompleteRxChunk(c0, std::move(acq.post));
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kSuccess));

  TransportMetrics snap;
  metrics_.Snapshot(snap);
  EXPECT_EQ(snap.recv_post_latency_us.Count(), 1);

  // Resolution failure notifies once and deduplicates duplicate PostInfo
  // frames.
  allow_resolve = false;
  resolve_calls = 0;
  recv_statuses.clear();
  EXPECT_THAT(tracker.AddResponder(Handle(11), infos, {}, util::MonoNowUs()),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(tracker.AddResponder(Handle(11), infos, {}, util::MonoNowUs()),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_EQ(resolve_calls, 1);
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kFailure));
  // Malformed PostInfo with non-sequential or duplicate reqids is rejected
  // before invoking resolve_cb_ or recv_cb_.
  resolve_calls = 0;
  recv_statuses.clear();
  const std::vector<RequestInfo> dup_reqid = {
      MakeReqInfo(ReqId(1), Op::kWrite, dst.size(), 1),
      MakeReqInfo(ReqId(1), Op::kWrite, dst.size(), 1),
  };
  EXPECT_THAT(tracker.AddResponder(Handle(12), dup_reqid, {}, util::MonoNowUs()),
              StatusIs(absl::StatusCode::kInvalidArgument));
  const std::vector<RequestInfo> non_dense_reqid = {
      MakeReqInfo(ReqId(2), Op::kWrite, dst.size(), 1),
  };
  EXPECT_THAT(
      tracker.AddResponder(Handle(13), non_dense_reqid, {}, util::MonoNowUs()),
      StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(resolve_calls, 0);
  EXPECT_TRUE(recv_statuses.empty());
}

TEST_F(PostTrackerTest, ResponderReadsIsolatedFromLocalInitiatorHandles) {
  std::vector<Byte> src(256, 0x5A);
  std::vector<Byte> local_dst(256, 0);
  std::vector<Status> recv_statuses;
  RecvPostCallback recv_cb =
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_statuses.push_back(s);
      };
  ResolveAddrCallback resolve_cb =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(src);
  };
  PostTracker tracker_a(peer_a_, metrics_, tracer_, &recv_cb, &resolve_cb);
  PostTracker tracker_b(peer_b_, metrics_, tracer_, &recv_cb, &resolve_cb);

  // Register a local read and reuse its handle on both remote peers.
  Status local_status = Status::kInProgress;
  const std::vector<Request> local_reqs = {
      {.op = Op::kRead, .laddr = local_dst.data(), .len = local_dst.size()}};
  const std::vector<RequestInfo> local_infos = {
      MakeReqInfo(ReqId(1), Op::kRead, local_dst.size(), 1)};
  const Handle local_h(7);
  auto local_post = tracker_a.AddInitiator(
      local_h, local_reqs, local_infos, [&](Status s) { local_status = s; },
      util::MonoNowUs(), TraceContext{});
  ASSERT_THAT(local_post, IsOk());

  // Two remote peers ALSO send Op::kRead with `local_h`: no collision and no
  // shadowing of the local initiator read.
  const std::vector<RequestInfo> remote_read = {
      MakeReqInfo(ReqId(1), Op::kRead, src.size(), 1)};
  auto post_a = tracker_a.AddResponder(local_h, remote_read, {}, 0);
  auto post_b = tracker_b.AddResponder(local_h, remote_read, {}, 0);
  ASSERT_THAT(post_a, IsOk());
  ASSERT_THAT(post_b, IsOk());
  EXPECT_EQ((*post_a)->peer(), peer_a_);
  EXPECT_EQ((*post_b)->peer(), peer_b_);

  // Duplicate remote read returns AlreadyExists without creating a second post.
  EXPECT_THAT(tracker_a.AddResponder(local_h, remote_read, {}, 0),
              StatusIs(absl::StatusCode::kAlreadyExists));

  // Complete both responder reads via kReadData ACKs; callbacks wait for each
  // responder read's TX ref to drop, and local read stays untouched.
  EXPECT_FALSE(tracker_a.AckTxChunk(MakeDataHeader(local_h, ReqId(1), 0, 0, 0),
                                    /*worker_id=*/1));
  EXPECT_TRUE(tracker_a.AckTxChunk(
      MakeReadDataHeader(local_h, ReqId(1), 0, 0, 0), /*worker_id=*/1));
  EXPECT_TRUE(tracker_b.AckTxChunk(
      MakeReadDataHeader(local_h, ReqId(1), 0, 0, 0), /*worker_id=*/1));
  EXPECT_TRUE(recv_statuses.empty());
  post_a->reset();
  post_b->reset();
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kSuccess, Status::kSuccess));
  EXPECT_EQ(local_status, Status::kInProgress);
  local_post->reset();

  // Responder read chunk-count mismatch returns InvalidArgument without
  // invoking recv_cb_.
  const std::vector<RequestInfo> bad_read = {
      MakeReqInfo(ReqId(1), Op::kRead, src.size(), 3)};
  EXPECT_THAT(tracker_a.AddResponder(Handle(2), bad_read, {}, 0),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(recv_statuses.size(), 2);
}

TEST_F(PostTrackerTest, FailIsolatesRolesAndDefersUntilAllRxPinsDrop) {
  std::vector<Byte> dst(2 * kChunkSize, 0);
  std::vector<Byte> src(256, 0x44);
  Status recv_status = Status::kInProgress;
  RecvPostCallback recv_cb =
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_status = s;
      };
  ResolveAddrCallback resolve_cb =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(src);
  };
  PostTracker tracker(peer_a_, metrics_, tracer_, &recv_cb, &resolve_cb);

  const std::vector<Request> reqs = {
      {.op = Op::kRead, .laddr = dst.data(), .len = dst.size()}};
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kRead, dst.size(), 2)};
  Status read_status = Status::kInProgress;
  int read_callbacks = 0;
  uint64_t errors_in_cb = 0;
  const Handle h(1);
  auto post = tracker.AddInitiator(
      h, reqs, infos,
      [&](Status s) {
        read_status = s;
        ++read_callbacks;
        errors_in_cb = metrics_.read.errors.Value();
      },
      util::MonoNowUs(), TraceContext{});
  ASSERT_THAT(post, IsOk());
  post->reset();

  // Also register a responder read with the exact same handle.
  const std::vector<RequestInfo> resp_read = {
      MakeReqInfo(ReqId(1), Op::kRead, src.size(), 1)};
  auto resp_post = tracker.AddResponder(h, resp_read, {}, 0);
  ASSERT_THAT(resp_post, IsOk());

  // Failing the responder post defers recv_cb_ until its TX ref drops, and
  // must not fail the initiator read or bump initiator error counters.
  EXPECT_TRUE(tracker.Fail(h, /*is_initiator=*/false));
  EXPECT_EQ(recv_status, Status::kInProgress);
  resp_post->reset();
  EXPECT_EQ(recv_status, Status::kFailure);
  EXPECT_EQ(read_callbacks, 0);
  EXPECT_EQ(metrics_.write.errors.Value(), 0);
  EXPECT_EQ(metrics_.read.errors.Value(), 0);

  // Acquire two concurrent RX chunks (simulating 2 sockets mid-Readv).
  const DataHeader c0 = MakeReadDataHeader(h, ReqId(1), 0, 0, kChunkSize);
  const DataHeader c1 =
      MakeReadDataHeader(h, ReqId(1), 1, kChunkSize, kChunkSize);
  auto acq0 = tracker.AcquireRxChunk(c0);
  auto acq1 = tracker.AcquireRxChunk(c1);
  ASSERT_EQ(acq0.state, ChunkState::kEmpty);
  ASSERT_EQ(acq1.state, ChunkState::kEmpty);

  // Failure arrives while both sockets hold RX refs: error counter increments
  // immediately, callback must be deferred until BOTH refs drop.
  EXPECT_TRUE(tracker.Fail(h, /*is_initiator=*/true));
  EXPECT_EQ(metrics_.read.errors.Value(), 1);
  EXPECT_EQ(read_callbacks, 0);

  // Completing chunk 0 still leaves chunk 1 referenced.
  tracker.CompleteRxChunk(c0, std::move(acq0.post));
  EXPECT_EQ(read_callbacks, 0);

  // Aborting chunk 1 drops the last reference -> fires deferred kFailure.
  tracker.AbortRxChunk(c1, std::move(acq1.post));
  EXPECT_EQ(read_callbacks, 1);
  EXPECT_EQ(read_status, Status::kFailure);
  EXPECT_EQ(errors_in_cb, 1);
}

TEST_F(PostTrackerTest, ConcurrentRxChunksAndFailNeverWriteAfterCallback) {
  PostTracker tracker(peer_a_, metrics_, tracer_);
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
    const Handle h(static_cast<uint32_t>(iter + 1));
    auto post = tracker.AddInitiator(
        h, reqs, infos,
        [&](Status) {
          freed.store(true, std::memory_order_release);
          buf.reset();
          callbacks.fetch_add(1, std::memory_order_relaxed);
          done.Notify();
        },
        util::MonoNowUs(), TraceContext{});
    ASSERT_THAT(post, IsOk());
    post->reset();

    std::vector<std::thread> workers;
    workers.reserve(4);
    for (uint32_t w = 0; w < 4; ++w) {
      workers.emplace_back([&, w]() {
        for (uint32_t c = w; c < kChunksPerPost; c += 4) {
          const DataHeader hdr = MakeReadDataHeader(
              h, ReqId(1), c, uint64_t{c} * kChunkSize, kChunkSize);
          if (auto acq = tracker.AcquireRxChunk(hdr);
              acq.state == ChunkState::kEmpty) {
            EXPECT_FALSE(freed.load(std::memory_order_acquire));
            acq.dst[0] = static_cast<Byte>(c);
            tracker.CompleteRxChunk(hdr, std::move(acq.post));
          }
        }
      });
    }
    std::thread failer([&]() {
      if (iter % 2 == 0) {
        tracker.Fail(h, /*is_initiator=*/true);
      }
    });
    for (std::thread& t : workers) t.join();
    failer.join();

    done.WaitForNotification();
    EXPECT_EQ(callbacks.load(), 1);
  }
}

TEST_F(PostTrackerTest, AddInitiatorValidationAndOpcodeRoutesCollidingHandles) {
  std::vector<Byte> buf(256, 0x11);
  std::vector<Byte> read_dst(256, 0x00);
  std::vector<Status> recv_statuses;
  RecvPostCallback recv_cb =
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_statuses.push_back(s);
      };
  ResolveAddrCallback resolve_cb =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(buf);
  };
  PostTracker tracker(peer_a_, metrics_, tracer_, &recv_cb, &resolve_cb);

  const std::vector<RequestInfo> write_infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};
  const std::vector<Request> valid_write = {
      {.op = Op::kWrite, .laddr = buf.data(), .len = buf.size()}};

  // AddInitiator rejects invalid handle, non-dense reqid, and null write
  // buffers.
  EXPECT_THAT(
      tracker.AddInitiator(kInvalidHandle, valid_write, write_infos, nullptr, 0,
                           {}),
      StatusIs(absl::StatusCode::kInvalidArgument));
  const std::vector<RequestInfo> bad_reqid_infos = {
      MakeReqInfo(ReqId(2), Op::kWrite, buf.size(), 1)};
  EXPECT_THAT(
      tracker.AddInitiator(Handle(1), valid_write, bad_reqid_infos, nullptr, 0,
                           {}),
      StatusIs(absl::StatusCode::kInvalidArgument));
  const std::vector<Request> null_write = {
      {.op = Op::kWrite, .laddr = nullptr, .len = buf.size()}};
  EXPECT_THAT(
      tracker.AddInitiator(Handle(1), null_write, write_infos, nullptr, 0, {}),
      StatusIs(absl::StatusCode::kInvalidArgument));

  // Duplicate active handle returns AlreadyExists.
  const Handle h(10);
  Status write_status = Status::kInProgress;
  auto active_write = tracker.AddInitiator(
      h, valid_write, write_infos, [&](Status s) { write_status = s; }, 0, {});
  ASSERT_THAT(active_write, IsOk());
  EXPECT_THAT(
      tracker.AddInitiator(h, valid_write, write_infos, nullptr, 0, {}),
      StatusIs(absl::StatusCode::kAlreadyExists));
  active_write->reset();

  // Simultaneous active initiator write AND responder read sharing the exact
  // same handle and reqid: kData ACK completes the initiator write and
  // kReadData ACK completes the responder read without collision.
  const std::vector<RequestInfo> resp_read = {
      MakeReqInfo(ReqId(1), Op::kRead, buf.size(), 1)};
  auto resp_post = tracker.AddResponder(h, resp_read, {}, 0);
  ASSERT_THAT(resp_post, IsOk());

  // Complete responder read first via kReadData ACK: initiator write must stay
  // in progress.
  EXPECT_TRUE(tracker.AckTxChunk(MakeReadDataHeader(h, ReqId(1), 0, 0, 0),
                                 /*worker_id=*/1));
  resp_post->reset();
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kSuccess));
  EXPECT_EQ(write_status, Status::kInProgress);

  // Now complete initiator write via kData ACK.
  EXPECT_TRUE(
      tracker.AckTxChunk(MakeDataHeader(h, ReqId(1), 0, 0, 0), /*worker_id=*/1));
  EXPECT_EQ(write_status, Status::kSuccess);

  // Simultaneous active initiator read AND responder write sharing the exact
  // same handle and reqid: kReadData targets read_dst and kData targets buf
  // without collision.
  const std::vector<Request> valid_read = {
      {.op = Op::kRead, .laddr = read_dst.data(), .len = read_dst.size()}};
  const std::vector<RequestInfo> read_infos = {
      MakeReqInfo(ReqId(1), Op::kRead, read_dst.size(), 1)};
  const Handle rh(11);
  Status read_status = Status::kInProgress;
  auto init_read = tracker.AddInitiator(
      rh, valid_read, read_infos, [&](Status s) { read_status = s; }, 0, {});
  ASSERT_THAT(init_read, IsOk());
  init_read->reset();
  ASSERT_THAT(tracker.AddResponder(rh, write_infos, {}, 0), IsOk());

  const DataHeader rd_chunk = MakeReadDataHeader(
      rh, ReqId(1), 0, 0, static_cast<uint32_t>(read_dst.size()));
  auto rd_acq = tracker.AcquireRxChunk(rd_chunk);
  ASSERT_EQ(rd_acq.state, ChunkState::kEmpty);
  EXPECT_EQ(rd_acq.dst, read_dst.data());
  tracker.CompleteRxChunk(rd_chunk, std::move(rd_acq.post));
  EXPECT_EQ(read_status, Status::kSuccess);

  const DataHeader wr_chunk =
      MakeDataHeader(rh, ReqId(1), 0, 0, static_cast<uint32_t>(buf.size()));
  auto wr_acq = tracker.AcquireRxChunk(wr_chunk);
  ASSERT_EQ(wr_acq.state, ChunkState::kEmpty);
  EXPECT_EQ(wr_acq.dst, buf.data());
  tracker.CompleteRxChunk(wr_chunk, std::move(wr_acq.post));
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kSuccess, Status::kSuccess));

  // Concurrent AckTxChunk and TX ref drop must always record latency and evict
  // before on_complete observes Status::kSuccess.
  for (uint64_t i = 0; i < 32; ++i) {
    absl::Notification done;
    uint64_t latency_count_in_cb = 0;
    const uint64_t expected_count = i + 1;
    const Handle wh(static_cast<uint32_t>(100 + i));
    auto p = tracker.AddInitiator(
        wh, valid_write, write_infos,
        [&](Status s) {
          EXPECT_EQ(s, Status::kSuccess);
          TransportMetrics snap;
          metrics_.Snapshot(snap);
          latency_count_in_cb = snap.write.e2e_latency_us.Count();
          done.Notify();
        },
        util::MonoNowUs(), TraceContext(/*is_traced=*/true));
    ASSERT_THAT(p, IsOk());
    std::thread dropper([&]() { p->reset(); });
    std::thread acker([&]() {
      EXPECT_TRUE(tracker.AckTxChunk(MakeDataHeader(wh, ReqId(1), 0, 0, 0),
                                     /*worker_id=*/2));
    });
    dropper.join();
    acker.join();
    done.WaitForNotification();
    EXPECT_EQ(latency_count_in_cb, expected_count);
  }
}

TEST_F(PostTrackerTest, LookupResponderTracksUnknownRegisteredAndFailed) {
  std::vector<Byte> buf(256, 0);
  bool allow_resolve = true;
  ResolveAddrCallback resolve_cb =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return allow_resolve ? absl::MakeSpan(buf) : absl::Span<Byte>();
  };
  PostTracker tracker(peer_a_, metrics_, tracer_, /*recv_cb=*/nullptr,
                      &resolve_cb);
  PostTracker invalid_peer_tracker(Endpoint(), metrics_, tracer_,
                                   /*recv_cb=*/nullptr, &resolve_cb);

  const Handle ok_handle(101);
  const Handle fail_handle(102);
  EXPECT_EQ(invalid_peer_tracker.LookupResponder(ok_handle),
            PostTracker::ResponderStatus::kUnknown);
  EXPECT_EQ(tracker.LookupResponder(kInvalidHandle),
            PostTracker::ResponderStatus::kUnknown);
  EXPECT_EQ(tracker.LookupResponder(ok_handle),
            PostTracker::ResponderStatus::kUnknown);

  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};
  ASSERT_THAT(tracker.AddResponder(ok_handle, infos, {}, 0), IsOk());
  EXPECT_EQ(tracker.LookupResponder(ok_handle),
            PostTracker::ResponderStatus::kRegistered);

  // Completing and evicting the post returns lookup to kUnknown.
  const DataHeader chunk =
      MakeDataHeader(ok_handle, ReqId(1), 0, 0, buf.size());
  auto acq = tracker.AcquireRxChunk(chunk);
  ASSERT_EQ(acq.state, ChunkState::kEmpty);
  tracker.CompleteRxChunk(chunk, std::move(acq.post));
  EXPECT_EQ(tracker.LookupResponder(ok_handle),
            PostTracker::ResponderStatus::kUnknown);

  // Resolve failure records kFailed.
  allow_resolve = false;
  EXPECT_THAT(tracker.AddResponder(fail_handle, infos, {}, 0),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_EQ(tracker.LookupResponder(fail_handle),
            PostTracker::ResponderStatus::kFailed);
}

TEST_F(PostTrackerTest, FailAllEvictsActivePostsAndClearsDedup) {
  std::vector<Byte> buf(256, 0x11);
  bool allow_resolve = true;
  std::vector<Status> recv_statuses;
  RecvPostCallback recv_cb =
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        recv_statuses.push_back(s);
      };
  ResolveAddrCallback resolve_cb =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return allow_resolve ? absl::MakeSpan(buf) : absl::Span<Byte>{};
  };
  PostTracker tracker_a(peer_a_, metrics_, tracer_, &recv_cb, &resolve_cb);
  PostTracker tracker_b(peer_b_, metrics_, tracer_, &recv_cb, &resolve_cb);

  const std::vector<Request> write_reqs = {
      {.op = Op::kWrite, .laddr = buf.data(), .len = buf.size()}};
  const std::vector<RequestInfo> write_infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};
  const std::vector<Request> read_reqs = {
      {.op = Op::kRead, .laddr = buf.data(), .len = buf.size()}};
  const std::vector<RequestInfo> read_infos = {
      MakeReqInfo(ReqId(1), Op::kRead, buf.size(), 1)};

  Status peer_a_write = Status::kInProgress;
  Status peer_a_read = Status::kInProgress;
  Status peer_b_write = Status::kInProgress;
  auto init_a_write = tracker_a.AddInitiator(
      Handle(1), write_reqs, write_infos, [&](Status s) { peer_a_write = s; },
      0, {});
  auto init_a_read = tracker_a.AddInitiator(
      Handle(2), read_reqs, read_infos, [&](Status s) { peer_a_read = s; }, 0,
      {});
  auto init_b_write = tracker_b.AddInitiator(
      Handle(3), write_reqs, write_infos, [&](Status s) { peer_b_write = s; },
      0, {});
  ASSERT_THAT(init_a_write, IsOk());
  ASSERT_THAT(init_a_read, IsOk());
  ASSERT_THAT(init_b_write, IsOk());
  init_a_write->reset();
  init_a_read->reset();
  init_b_write->reset();

  auto resp_a_write = tracker_a.AddResponder(Handle(10), write_infos, {}, 0);
  auto resp_a_read = tracker_a.AddResponder(Handle(11), read_infos, {}, 0);
  auto resp_b_write = tracker_b.AddResponder(Handle(10), write_infos, {}, 0);
  ASSERT_THAT(resp_a_write, IsOk());
  ASSERT_THAT(resp_a_read, IsOk());
  ASSERT_THAT(resp_b_write, IsOk());
  resp_a_write->reset();
  resp_a_read->reset();
  resp_b_write->reset();

  // Record a failed responder registration for both peers.
  allow_resolve = false;
  EXPECT_THAT(tracker_a.AddResponder(Handle(20), write_infos, {}, 0),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(tracker_b.AddResponder(Handle(20), write_infos, {}, 0),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  recv_statuses.clear();

  // FailAll() on peer A evicts its 4 active posts and clears its
  // failed_responders_ entry while leaving peer B untouched; callbacks wait
  // until evicted drops.
  std::vector<std::shared_ptr<ActivePost>> evicted = tracker_a.FailAll();
  EXPECT_EQ(evicted.size(), 4);
  EXPECT_EQ(peer_a_write, Status::kInProgress);
  EXPECT_EQ(peer_a_read, Status::kInProgress);
  EXPECT_EQ(peer_b_write, Status::kInProgress);
  EXPECT_TRUE(recv_statuses.empty());
  EXPECT_EQ(metrics_.write.errors.Value(), 1);
  EXPECT_EQ(metrics_.read.errors.Value(), 1);
  EXPECT_EQ(tracker_a.LookupResponder(Handle(20)),
            PostTracker::ResponderStatus::kUnknown);
  EXPECT_EQ(tracker_b.LookupResponder(Handle(20)),
            PostTracker::ResponderStatus::kFailed);

  evicted.clear();
  EXPECT_EQ(peer_a_write, Status::kFailure);
  EXPECT_EQ(peer_a_read, Status::kFailure);
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kFailure, Status::kFailure));

  // Peer B's active initiator and responder posts remain intact.
  EXPECT_EQ(peer_b_write, Status::kInProgress);
  EXPECT_EQ(tracker_b.LookupResponder(Handle(10)),
            PostTracker::ResponderStatus::kRegistered);
  EXPECT_TRUE(tracker_b.AckTxChunk(MakeDataHeader(Handle(3), ReqId(1), 0, 0, 0),
                                   /*worker_id=*/1));
  EXPECT_EQ(peer_b_write, Status::kSuccess);

  // Subsequent FailAll() is a no-op.
  EXPECT_TRUE(tracker_a.FailAll().empty());
}

TEST_F(PostTrackerTest, FlatStorageMultiWordTxBitsetAndMultiReqRxOffsets) {
  PostTracker tracker(peer_a_, metrics_, tracer_);

  // 1. TX write with 65 requests (64 single-chunk + 1 three-chunk = 67 chunks)
  // crossing the 64-bit bitset word boundary.
  std::vector<Byte> small_buf(16, 0xAB);
  std::vector<Byte> multi_buf(2 * kChunkSize + 16, 0xCD);
  std::vector<Request> tx_reqs;
  std::vector<RequestInfo> tx_infos;
  tx_reqs.reserve(65);
  tx_infos.reserve(65);
  for (uint32_t i = 0; i < 64; ++i) {
    tx_reqs.push_back(
        {.op = Op::kWrite, .laddr = small_buf.data(), .len = small_buf.size()});
    tx_infos.push_back(
        MakeReqInfo(ReqId(i + 1), Op::kWrite, small_buf.size(), 1));
  }
  tx_reqs.push_back(
      {.op = Op::kWrite, .laddr = multi_buf.data(), .len = multi_buf.size()});
  tx_infos.push_back(MakeReqInfo(ReqId(65), Op::kWrite, multi_buf.size(), 3));

  Status tx_status = Status::kInProgress;
  const Handle tx_h(200);
  auto tx_post = tracker.AddInitiator(
      tx_h, tx_reqs, tx_infos, [&](Status s) { tx_status = s; }, 0,
      TraceContext(/*is_traced=*/true));
  ASSERT_THAT(tx_post, IsOk());
  tx_post->reset();

  // Out-of-range reqids rejected.
  EXPECT_FALSE(tracker.AckTxChunk(MakeDataHeader(tx_h, kInvalidReqId, 0, 0, 0),
                                  /*worker_id=*/1));
  EXPECT_FALSE(tracker.AckTxChunk(MakeDataHeader(tx_h, ReqId(66), 0, 0, 0),
                                  /*worker_id=*/1));

  // Ack requests 1..64 (word 0, bits 0..63), plus duplicate on bit 63.
  for (uint32_t i = 1; i <= 64; ++i) {
    EXPECT_FALSE(tracker.AckTxChunk(MakeDataHeader(tx_h, ReqId(i), 0, 0, 0),
                                    /*worker_id=*/1));
  }
  EXPECT_FALSE(tracker.AckTxChunk(MakeDataHeader(tx_h, ReqId(64), 0, 0, 0),
                                  /*worker_id=*/1));

  // Ack request 65 chunks 0..2 (word 1, bits 64..66), plus duplicate on bit 64.
  EXPECT_FALSE(tracker.AckTxChunk(MakeDataHeader(tx_h, ReqId(65), 0, 0, 0),
                                  /*worker_id=*/1));
  EXPECT_FALSE(tracker.AckTxChunk(MakeDataHeader(tx_h, ReqId(65), 0, 0, 0),
                                  /*worker_id=*/1));
  EXPECT_FALSE(tracker.AckTxChunk(
      MakeDataHeader(tx_h, ReqId(65), 1, kChunkSize, 0), /*worker_id=*/1));
  EXPECT_TRUE(tracker.AckTxChunk(
      MakeDataHeader(tx_h, ReqId(65), 2, 2 * kChunkSize, 0), /*worker_id=*/1));
  EXPECT_EQ(tx_status, Status::kSuccess);

  int req_done_events = 0;
  int all_done_events = 0;
  for (const TraceEvent& ev : tracer_.Buffer().Snapshot()) {
    if (ev.stage == TraceStage::kRequestDone) ++req_done_events;
    if (ev.stage == TraceStage::kAllRequestsDone) ++all_done_events;
  }
  EXPECT_EQ(req_done_events, 65);
  EXPECT_EQ(all_done_events, 1);

  // 2. Multi-request RX read verifies per-request flat chunk_base isolation.
  std::vector<Byte> rx_buf1(kChunkSize + 64, 0);
  std::vector<Byte> rx_buf2(32, 0);
  const std::vector<Request> rx_reqs = {
      {.op = Op::kRead, .laddr = rx_buf1.data(), .len = rx_buf1.size()},
      {.op = Op::kRead, .laddr = rx_buf2.data(), .len = rx_buf2.size()},
  };
  const std::vector<RequestInfo> rx_infos = {
      MakeReqInfo(ReqId(1), Op::kRead, rx_buf1.size(), 2),
      MakeReqInfo(ReqId(2), Op::kRead, rx_buf2.size(), 1),
  };
  Status rx_status = Status::kInProgress;
  const Handle rx_h(201);
  auto rx_post = tracker.AddInitiator(
      rx_h, rx_reqs, rx_infos, [&](Status s) { rx_status = s; }, 0,
      TraceContext{});
  ASSERT_THAT(rx_post, IsOk());
  rx_post->reset();

  EXPECT_EQ(
      tracker.AcquireRxChunk(MakeReadDataHeader(rx_h, kInvalidReqId, 0, 0, 32))
          .state,
      ChunkState::kInvalid);
  EXPECT_EQ(
      tracker.AcquireRxChunk(MakeReadDataHeader(rx_h, ReqId(3), 0, 0, 32))
          .state,
      ChunkState::kInvalid);

  const DataHeader r2c0 = MakeReadDataHeader(rx_h, ReqId(2), 0, 0, 32);
  auto acq = tracker.AcquireRxChunk(r2c0);
  ASSERT_EQ(acq.state, ChunkState::kEmpty);
  EXPECT_EQ(acq.dst, rx_buf2.data());
  tracker.CompleteRxChunk(r2c0, std::move(acq.post));
  EXPECT_EQ(rx_status, Status::kInProgress);

  const DataHeader r1c0 = MakeReadDataHeader(rx_h, ReqId(1), 0, 0, kChunkSize);
  acq = tracker.AcquireRxChunk(r1c0);
  ASSERT_EQ(acq.state, ChunkState::kEmpty);
  EXPECT_EQ(acq.dst, rx_buf1.data());
  tracker.CompleteRxChunk(r1c0, std::move(acq.post));
  EXPECT_EQ(rx_status, Status::kInProgress);

  const DataHeader r1c1 = MakeReadDataHeader(rx_h, ReqId(1), 1, kChunkSize, 64);
  acq = tracker.AcquireRxChunk(r1c1);
  ASSERT_EQ(acq.state, ChunkState::kEmpty);
  EXPECT_EQ(acq.dst, rx_buf1.data() + kChunkSize);
  tracker.CompleteRxChunk(r1c1, std::move(acq.post));
  EXPECT_EQ(rx_status, Status::kSuccess);
}

TEST_F(PostTrackerTest, FailAndFailAllMarkTerminalBeforeEvicting) {
  std::vector<Byte> buf(256, 0x11);
  ResolveAddrCallback resolve_cb =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(buf);
  };
  PostTracker tracker(peer_a_, metrics_, tracer_, /*recv_cb=*/nullptr,
                      &resolve_cb);

  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf.data(), .len = buf.size()}};
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};
  constexpr Handle kHandle(1);

  for (int iter = 0; iter < 64; ++iter) {
    auto init_post =
        tracker.AddInitiator(kHandle, reqs, infos, nullptr, 0, {});
    ASSERT_THAT(init_post, IsOk());
    auto resp_post = tracker.AddResponder(kHandle, infos, {}, 0);
    ASSERT_THAT(resp_post, IsOk());

    std::thread failer([&]() {
      if (iter % 2 == 0) {
        EXPECT_TRUE(tracker.Fail(kHandle, /*is_initiator=*/true));
        EXPECT_TRUE(tracker.Fail(kHandle, /*is_initiator=*/false));
      } else {
        (void)tracker.FailAll();
      }
    });

    // Spin until the handle is evicted and can be re-inserted; by then, the
    // evicted posts must already be terminal.
    std::shared_ptr<ActivePost> next_init;
    while (next_init == nullptr) {
      auto res = tracker.AddInitiator(kHandle, reqs, infos, nullptr, 0, {});
      if (res.ok()) {
        EXPECT_FALSE((*init_post)->IsInProgress());
        next_init = std::move(*res);
      } else {
        ASSERT_THAT(res, StatusIs(absl::StatusCode::kAlreadyExists));
      }
    }
    std::shared_ptr<ActivePost> next_resp;
    while (next_resp == nullptr) {
      auto res = tracker.AddResponder(kHandle, infos, {}, 0);
      if (res.ok()) {
        EXPECT_FALSE((*resp_post)->IsInProgress());
        next_resp = std::move(*res);
      } else {
        ASSERT_THAT(res, StatusIs(absl::StatusCode::kAlreadyExists));
      }
    }
    failer.join();

    // Clean up the re-inserted posts for the next iteration.
    (void)tracker.FailAll();
  }
}

TEST_F(PostTrackerTest, FailedRespondersRingEvictsFifoWithoutDroppingRecent) {
  int resolve_calls = 0;
  int failure_callbacks = 0;
  RecvPostCallback recv_cb =
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        if (s == Status::kFailure) ++failure_callbacks;
      };
  ResolveAddrCallback resolve_cb =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    ++resolve_calls;
    return {};
  };
  PostTracker tracker(peer_a_, metrics_, tracer_, &recv_cb, &resolve_cb);

  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, 256, 1)};

  // Exceed the 256-entry ring by 10 handles: only the oldest 10 handles evict,
  // while the most recent 256 (including handles straddling the wrap boundary)
  // remain deduplicated.
  constexpr uint32_t kCap = 256;
  constexpr uint32_t kOverflow = 10;
  for (uint32_t i = 1; i <= kCap + kOverflow; ++i) {
    EXPECT_THAT(tracker.AddResponder(Handle(i), infos, {}, 0),
                StatusIs(absl::StatusCode::kFailedPrecondition));
  }
  EXPECT_EQ(resolve_calls, static_cast<int>(kCap + kOverflow));
  EXPECT_EQ(failure_callbacks, static_cast<int>(kCap + kOverflow));

  for (uint32_t i = 1; i <= kOverflow; ++i) {
    EXPECT_EQ(tracker.LookupResponder(Handle(i)),
              PostTracker::ResponderStatus::kUnknown);
  }
  for (uint32_t i = kOverflow + 1; i <= kCap + kOverflow; ++i) {
    EXPECT_EQ(tracker.LookupResponder(Handle(i)),
              PostTracker::ResponderStatus::kFailed);
  }

  // A duplicate PostInfo for Handle(256) arriving after the wrap must not
  // re-run resolve_cb or double-fire recv_cb.
  EXPECT_THAT(tracker.AddResponder(Handle(kCap), infos, {}, 0),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_EQ(resolve_calls, static_cast<int>(kCap + kOverflow));
  EXPECT_EQ(failure_callbacks, static_cast<int>(kCap + kOverflow));

  // FailAll() resets the cache cleanly so subsequent bursts still evict FIFO.
  EXPECT_TRUE(tracker.FailAll().empty());
  EXPECT_EQ(tracker.LookupResponder(Handle(kCap + kOverflow)),
            PostTracker::ResponderStatus::kUnknown);
  for (uint32_t i = 1; i <= kCap + 1; ++i) {
    EXPECT_THAT(tracker.AddResponder(Handle(i), infos, {}, 0),
                StatusIs(absl::StatusCode::kFailedPrecondition));
  }
  EXPECT_EQ(tracker.LookupResponder(Handle(1)),
            PostTracker::ResponderStatus::kUnknown);
  EXPECT_EQ(tracker.LookupResponder(Handle(2)),
            PostTracker::ResponderStatus::kFailed);
  EXPECT_EQ(tracker.LookupResponder(Handle(kCap + 1)),
            PostTracker::ResponderStatus::kFailed);
}

}  // namespace
}  // namespace peregrine::internal::testing
