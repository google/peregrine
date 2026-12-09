#include "peregrine/src/internal/engine2/tcp_channel_session.h"

#include <sys/types.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/channel/channel_type.h"
#include "peregrine/src/internal/chunk/chunk_tracker.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/chunk/header_flatbuf.h"
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/post_tracker.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_event.h"
#include "peregrine/src/internal/trace/trace_recorder.h"

namespace peregrine::internal::engine2 {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

// In-memory bidirectional byte pipe backing a pair of `FakeStreamChannel`s.
struct Pipe {
  static constexpr size_t kDefaultMaxIo = 2 * kChunkSize;

  std::deque<Byte> a_to_b;
  std::deque<Byte> b_to_a;
  size_t a_to_b_writes = 0;
  size_t b_to_a_writes = 0;
  size_t max_write = kDefaultMaxIo;
  size_t max_read = kDefaultMaxIo;
  bool fail_write = false;
  bool fail_read = false;
};

// Non-blocking in-memory stream `Channel` over one side of a `Pipe`.
class FakeStreamChannel final : public Channel {
 public:
  FakeStreamChannel(std::shared_ptr<Pipe> pipe, bool is_a)
      : pipe_(std::move(pipe)), is_a_(is_a) {}

  ChannelType Type() const override { return ChannelType::kMemStream; }
  bool IsBlocking() const override { return false; }

  ssize_t Write(IoVecCursor& iovecs) override {
    if (pipe_->fail_write) return -1;
    std::deque<Byte>& out = is_a_ ? pipe_->a_to_b : pipe_->b_to_a;
    size_t budget = pipe_->max_write;
    size_t written = 0;
    while (budget > 0 && iovecs.RemainingBytes() > 0) {
      const IoVec* cur = iovecs.Head();
      const size_t n = std::min(budget, cur->iov_len);
      const auto* bytes = static_cast<const Byte*>(cur->iov_base);
      out.insert(out.end(), bytes, bytes + n);
      iovecs.Advance(n);
      budget -= n;
      written += n;
    }
    if (written > 0) {
      ++(is_a_ ? pipe_->a_to_b_writes : pipe_->b_to_a_writes);
    }
    return static_cast<ssize_t>(written);
  }

  ssize_t Read(IoVecCursor& iovecs) override {
    if (pipe_->fail_read) return -1;
    std::deque<Byte>& in = is_a_ ? pipe_->b_to_a : pipe_->a_to_b;
    size_t budget = std::min(pipe_->max_read, in.size());
    size_t read_bytes = 0;
    while (budget > 0 && iovecs.RemainingBytes() > 0) {
      const IoVec* cur = iovecs.Head();
      const size_t n = std::min(budget, cur->iov_len);
      auto* dst = static_cast<Byte*>(cur->iov_base);
      for (size_t i = 0; i < n; ++i) {
        dst[i] = in.front();
        in.pop_front();
      }
      iovecs.Advance(n);
      budget -= n;
      read_bytes += n;
    }
    return static_cast<ssize_t>(read_bytes);
  }

  ssize_t Discard(size_t len) override {
    if (pipe_->fail_read) return -1;
    std::deque<Byte>& in = is_a_ ? pipe_->b_to_a : pipe_->a_to_b;
    const size_t n = std::min({len, pipe_->max_read, in.size()});
    in.erase(in.begin(), in.begin() + static_cast<ptrdiff_t>(n));
    return static_cast<ssize_t>(n);
  }

  void Shutdown() override {}
  std::string ToString() const override { return "fake_stream"; }

 private:
  std::shared_ptr<Pipe> pipe_;
  bool is_a_;
};

// Pumps `a` and `b` until both sides are idle with empty pipes.
void Pump(TcpChannelSession& a, TcpChannelSession& b, const Pipe& pipe) {
  for (int iter = 0; iter < 100000; ++iter) {
    bool a_more = false;
    bool b_more = false;
    bool a_rx_more = false;
    bool b_rx_more = false;
    a.ClearTxBlocked();
    b.ClearTxBlocked();
    ASSERT_TRUE(a.DriveTx(a_more));
    ASSERT_TRUE(b.DriveRx(b_rx_more));
    ASSERT_TRUE(b.DriveTx(b_more));
    ASSERT_TRUE(a.DriveRx(a_rx_more));
    if (!a_more && !b_more && !a_rx_more && !b_rx_more && !a.IsTxBlocked() &&
        !b.IsTxBlocked() && pipe.a_to_b.empty() && pipe.b_to_a.empty() &&
        !a.HasPendingControl() && !b.HasPendingControl()) {
      return;
    }
  }
  FAIL() << "Pump did not converge";
}

class TcpChannelSessionTest : public ::testing::Test {
 protected:
  TcpChannelSessionTest()
      : peer_a_(Endpoint::Create("127.0.0.1:10001")),
        peer_b_(Endpoint::Create("127.0.0.1:10002")),
        tracer_a_(TraceConfig{.sample_every_n = 0}),
        tracer_b_(TraceConfig{.sample_every_n = 0}),
        tracker_a_(
            metrics_a_, tracer_a_, /*recv_cb=*/nullptr,
            [this](const Metadata&, const Metadata&) -> absl::Span<Byte> {
              return resolve_dst_a_;
            }),
        tracker_b_(
            metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
            [this](const Metadata&, const Metadata&) -> absl::Span<Byte> {
              return resolve_dst_b_;
            }) {}

  std::shared_ptr<QueuedPost> RegisterAndMakePost(
      PostTracker& tracker, Byte* src, Byte* dst, size_t len,
      ActivePost::OnDone on_complete = nullptr, TraceContext trace_ctx = {}) {
    const uint32_t nchunks = static_cast<uint32_t>((len - 1) / kChunkSize + 1);
    std::vector<Request> reqs = {
        {.op = Op::kWrite, .laddr = src, .raddr = dst, .len = len}};
    std::vector<RequestInfo> req_infos = {RequestInfo{
        .reqid = ReqId(1),
        .nchunks = nchunks,
        .raddr = addr_t(0),
        .total_len = len,
        .op = Op::kWrite,
        .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
    }};
    const PeerId& local_peer = &tracker == &tracker_a_ ? peer_a_ : peer_b_;
    const PeerId& remote_peer = &tracker == &tracker_a_ ? peer_b_ : peer_a_;
    const Handle handle(next_handle_++);
    auto state = tracker.AddInitiator(handle, remote_peer, reqs, req_infos,
                                      std::move(on_complete),
                                      /*start_mono_us=*/0, trace_ctx);
    EXPECT_TRUE(state.ok());
    auto qp = std::make_shared<QueuedPost>();
    if (!state.ok()) return qp;
    qp->post.handle = (*state)->handle();
    qp->post.trace_ctx = trace_ctx;
    qp->post.requests = std::move(reqs);
    qp->req_infos = std::move(req_infos);
    qp->post_info.resize(
        HeaderUtil::PostInfoFrameSize(qp->req_infos.size()).value());
    EXPECT_TRUE(HeaderUtil::SerializePostInfo(qp->post.handle, local_peer,
                                              qp->post.metadata, qp->req_infos,
                                              absl::MakeSpan(qp->post_info)));
    qp->state = std::move(*state);
    return qp;
  }

  uint32_t next_handle_ = 1;
  PeerId peer_a_;
  PeerId peer_b_;
  EngineMetrics metrics_a_;
  EngineMetrics metrics_b_;
  TraceRecorder tracer_a_;
  TraceRecorder tracer_b_;
  absl::Span<Byte> resolve_dst_a_;
  absl::Span<Byte> resolve_dst_b_;
  PostTracker tracker_a_;
  PostTracker tracker_b_;
  PeerWorkQueue queue_a_;
  PeerWorkQueue queue_b_;
};

TEST_F(TcpChannelSessionTest, MultiChunkWriteTransfersDataAndEvictsIncoming) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  const size_t len = kChunkSize + 1234;
  std::vector<Byte> src(len);
  for (size_t i = 0; i < len; ++i) src[i] = static_cast<Byte>(i * 31 + 7);
  std::vector<Byte> dst(len, 0);
  resolve_dst_b_ = absl::MakeSpan(dst);

  Status done_status = Status::kInProgress;
  auto qp = RegisterAndMakePost(tracker_a_, src.data(), dst.data(), len,
                                [&](Status s) { done_status = s; });
  const Handle handle = qp->post.handle;
  queue_a_.Enqueue(std::move(qp));

  Pump(sender, receiver, *pipe);

  EXPECT_EQ(done_status, Status::kSuccess);
  EXPECT_EQ(dst, src);
  EXPECT_EQ(metrics_a_.write.bytes.Value(), len);
  EXPECT_EQ(metrics_a_.write.errors.Value(), 0);
  // Completed responder tracker entry must be evicted.
  EXPECT_FALSE(tracker_b_.Fail(peer_a_, handle, /*is_initiator=*/false));
  EXPECT_THAT(tracer_a_.Buffer().Snapshot(), IsEmpty());
}

TEST_F(TcpChannelSessionTest, PartialWritesAndReadsWithBackpressure) {
  auto pipe = std::make_shared<Pipe>();
  pipe->max_write = 17;
  pipe->max_read = 13;

  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  std::vector<Byte> src(1024);
  for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<Byte>(i & 0xff);
  std::vector<Byte> dst(src.size(), 0);
  resolve_dst_b_ = absl::MakeSpan(dst);

  Status done_status = Status::kInProgress;
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src.data(), dst.data(),
                                       src.size(),
                                       [&](Status s) { done_status = s; }));

  // First DriveTx should hit backpressure because max_write=17 < 64B header.
  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  EXPECT_TRUE(sender.IsTxBlocked());
  EXPECT_FALSE(has_more);

  Pump(sender, receiver, *pipe);

  EXPECT_EQ(done_status, Status::kSuccess);
  EXPECT_EQ(dst, src);
}

TEST_F(TcpChannelSessionTest, UnresolvedDestinationFailsSender) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  std::vector<Byte> src(256, 0xAB);
  Status done_status = Status::kInProgress;
  // Empty `resolve_dst_b_` rejects the post on receiver.
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src.data(), /*dst=*/nullptr,
                                       src.size(),
                                       [&](Status s) { done_status = s; }));

  Pump(sender, receiver, *pipe);

  EXPECT_EQ(done_status, Status::kFailure);
  EXPECT_EQ(metrics_a_.write.errors.Value(), 1);
}

TEST_F(TcpChannelSessionTest, RejectsInvalidAndOversizedHeaders) {
  {
    auto pipe = std::make_shared<Pipe>();
    TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                               peer_a_, queue_b_, tracker_b_, metrics_b_,
                               tracer_b_, /*worker_id=*/0);
    // 64 bytes of garbage fail header deserialization.
    pipe->a_to_b.insert(pipe->a_to_b.end(), HeaderUtil::kSize, 0xff);
    bool has_more = false;
    EXPECT_FALSE(receiver.DriveRx(has_more));
  }
  {
    auto pipe = std::make_shared<Pipe>();
    TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                               peer_a_, queue_b_, tracker_b_, metrics_b_,
                               tracer_b_, /*worker_id=*/0);
    // Oversized PostInfoHeader (> 4 MiB) is rejected before allocating.
    PostInfoHeader big = {};
    big.opcode = Opcode::kPostInfo;
    big.handle = Handle(1);
    big.len = 8 * 1024 * 1024;
    big.peer = peer_a_;
    const std::string raw = HeaderUtil::Serialize(big);
    pipe->a_to_b.insert(pipe->a_to_b.end(), raw.begin(), raw.end());
    bool has_more = false;
    EXPECT_FALSE(receiver.DriveRx(has_more));
  }
}

TEST_F(TcpChannelSessionTest, DrainsChunkExceedingRequestTotalLenSafely) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/0);

  // Register a 16-byte destination buffer with a sentinel guard byte after it.
  std::vector<Byte> dst(32, 0x5A);
  resolve_dst_b_ = absl::MakeSpan(dst);
  const std::vector<RequestInfo> reqs = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = 16,
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  ASSERT_TRUE(
      tracker_b_.AddResponder(peer_a_, Handle(5), reqs, {}, /*start_us=*/0)
          .accepted);

  // Malicious chunk claims len=32 (> total_len=16). Must be drained, not
  // written.
  DataHeader bad = {};
  bad.opcode = Opcode::kData;
  bad.handle = Handle(5);
  bad.len = 32;
  bad.reqid = ReqId(1);
  bad.index = chunk_t(0);
  bad.byte_offset = 0;
  const std::string hdr = HeaderUtil::Serialize(bad);
  pipe->a_to_b.insert(pipe->a_to_b.end(), hdr.begin(), hdr.end());
  pipe->a_to_b.insert(pipe->a_to_b.end(), 32, 0xEE);

  bool has_more = false;
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_TRUE(pipe->a_to_b.empty());
  EXPECT_FALSE(receiver.HasPendingControl());  // no ACK sent for invalid chunk
  for (const Byte b : dst) EXPECT_EQ(b, 0x5A);
}

TEST_F(TcpChannelSessionTest, DestructionFailsActiveOutgoingPost) {
  auto pipe = std::make_shared<Pipe>();
  pipe->max_write = 16;  // stall mid-frame

  std::vector<Byte> src(128, 1);
  std::vector<Byte> dst(128, 0);
  Status done_status = Status::kInProgress;
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src.data(), dst.data(),
                                       src.size(),
                                       [&](Status s) { done_status = s; }));

  {
    TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                             peer_b_, queue_a_, tracker_a_, metrics_a_,
                             tracer_a_, /*worker_id=*/0);
    bool has_more = false;
    ASSERT_TRUE(sender.DriveTx(has_more));
    EXPECT_TRUE(sender.IsTxBlocked());
  }
  EXPECT_EQ(done_status, Status::kFailure);
  EXPECT_EQ(metrics_a_.write.errors.Value(), 1);
}

TEST_F(TcpChannelSessionTest, DriveRxYieldsAtReadBudget) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/0);

  // Queue 40 valid ACK headers (> kReadBudget = 32).
  DataHeader ack = {};
  ack.opcode = Opcode::kData;
  ack.handle = Handle(77);
  ack.len = 0;
  ack.reqid = ReqId(1);
  ack.index = chunk_t(0);
  const std::string raw = HeaderUtil::Serialize(ack);
  for (int i = 0; i < 40; ++i) {
    pipe->a_to_b.insert(pipe->a_to_b.end(), raw.begin(), raw.end());
  }

  bool has_more = false;
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_FALSE(pipe->a_to_b.empty());

  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_TRUE(pipe->a_to_b.empty());
}

TEST_F(TcpChannelSessionTest, DriveRxClosesOnTruncatedFrameBeforePeerClose) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/0);

  // Peer writes a truncated header (16 of 64 bytes) and closes cleanly (FIN).
  pipe->a_to_b.assign(16, 0x42);

  bool has_more = false;
  EXPECT_FALSE(receiver.DriveRx(has_more, /*peer_closed=*/true));
  EXPECT_FALSE(has_more);
  EXPECT_TRUE(pipe->a_to_b.empty());
}

TEST_F(TcpChannelSessionTest, TracedChunkRecordsTxRxAndAckStages) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  std::vector<Byte> src(1024, 0x5C);
  std::vector<Byte> dst(src.size(), 0);
  resolve_dst_b_ = absl::MakeSpan(dst);
  Status done_status = Status::kInProgress;
  auto qp = RegisterAndMakePost(
      tracker_a_, src.data(), dst.data(), src.size(),
      [&](Status s) { done_status = s; }, TraceContext(/*is_traced=*/true));
  const Handle handle = qp->post.handle;
  queue_a_.Enqueue(std::move(qp));

  Pump(sender, receiver, *pipe);
  EXPECT_EQ(done_status, Status::kSuccess);
  EXPECT_EQ(dst, src);

  const std::vector<TraceEvent> events = tracer_a_.Buffer().Snapshot();
  std::vector<TraceStage> stages;
  stages.reserve(events.size());
  for (const TraceEvent& ev : events) {
    EXPECT_EQ(ev.handle, handle.value());
    stages.push_back(ev.stage);
    if (ev.stage == TraceStage::kWorkerDequeued ||
        ev.stage == TraceStage::kTxWriteDone) {
      EXPECT_EQ(ev.worker_id, 1);  // 1-based TX worker ID for worker_id=0
    } else if (ev.stage == TraceStage::kTxAckRcvd) {
      EXPECT_EQ(ev.worker_id, -2);  // negative 1-based RX ID for worker_id=1
      EXPECT_EQ(ev.metadata,
                static_cast<uint8_t>(ChunkTracker::ChunkStatus::kEmpty));
    } else if (ev.stage == TraceStage::kRequestDone ||
               ev.stage == TraceStage::kAllRequestsDone) {
      EXPECT_EQ(ev.worker_id, 1);
    }
  }
  EXPECT_THAT(stages,
              ElementsAre(TraceStage::kWorkerDequeued, TraceStage::kTxWriteDone,
                          TraceStage::kTxAckRcvd, TraceStage::kRequestDone,
                          TraceStage::kAllRequestsDone));
}

TEST_F(TcpChannelSessionTest, TracedDuplicateChunkStampsDoneStatusInReAck) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/2);

  // Register a 2-chunk request so chunk 1 completion does not evict the entry.
  std::vector<Byte> dst(kChunkSize + 64, 0);
  resolve_dst_b_ = absl::MakeSpan(dst);
  const std::vector<RequestInfo> reqs = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 2,
      .raddr = addr_t(0),
      .total_len = dst.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  ASSERT_TRUE(
      tracker_b_.AddResponder(peer_a_, Handle(66), reqs, {}, /*start_us=*/0)
          .accepted);

  // Mark chunk 1 (64 bytes) already completed so an incoming chunk 1 is a
  // duplicate.
  DataHeader dup = {};
  dup.opcode = Opcode::kData;
  dup.handle = Handle(66);
  dup.len = 64;
  dup.reqid = ReqId(1);
  dup.index = chunk_t(1);
  dup.byte_offset = kChunkSize;
  {
    auto acq = tracker_b_.AcquireRxChunk(peer_a_, dup);
    ASSERT_EQ(acq.state, ChunkState::kEmpty);
    tracker_b_.CompleteRxChunk(dup, std::move(acq.post));
  }

  dup.trace.SetTraced();
  const std::string hdr = HeaderUtil::Serialize(dup);
  pipe->a_to_b.insert(pipe->a_to_b.end(), hdr.begin(), hdr.end());
  pipe->a_to_b.insert(pipe->a_to_b.end(), 64, 0x33);

  bool has_more = false;
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.HasPendingControl());
  ASSERT_TRUE(receiver.DriveTx(has_more));
  ASSERT_EQ(pipe->b_to_a.size(), HeaderUtil::kSize);

  const std::string raw_ack(pipe->b_to_a.begin(), pipe->b_to_a.end());
  DataHeader ack = {};
  ASSERT_TRUE(HeaderUtil::Deserialize(raw_ack, ack));
  EXPECT_TRUE(ack.IsAck());
  EXPECT_TRUE(ack.trace.IsTraced());
  EXPECT_EQ(ack.trace.rx_worker_id, -3);  // negative 1-based for worker_id=2
  EXPECT_EQ(ack.trace.rx_chunk_status,
            static_cast<uint8_t>(ChunkTracker::ChunkStatus::kDone));
}

TEST_F(TcpChannelSessionTest, CoalescesMultipleAcksIntoSingleWrite) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  constexpr size_t kNumChunks = 8;
  const size_t len = kNumChunks * kChunkSize;
  std::vector<Byte> src(len);
  for (size_t i = 0; i < len; ++i) src[i] = static_cast<Byte>(i * 17 + 3);
  std::vector<Byte> dst(len, 0);
  resolve_dst_b_ = absl::MakeSpan(dst);

  Status done_status = Status::kInProgress;
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src.data(), dst.data(), len,
                                       [&](Status s) { done_status = s; }));

  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  EXPECT_FALSE(has_more);
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_FALSE(has_more);
  ASSERT_TRUE(receiver.HasPendingControl());

  // All 8 queued ACKs must flush together in a single write call.
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_FALSE(receiver.HasPendingControl());
  EXPECT_EQ(pipe->b_to_a_writes, 1);
  EXPECT_EQ(pipe->b_to_a.size(), kNumChunks * HeaderUtil::kSize);

  ASSERT_TRUE(sender.DriveRx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_EQ(done_status, Status::kSuccess);
  EXPECT_EQ(dst, src);
}

TEST_F(TcpChannelSessionTest,
       PartialControlWritePreservesInFlightBatchWhileQueueingMore) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  constexpr size_t kBatchChunks = 4;
  const size_t batch_len = kBatchChunks * kChunkSize;
  std::vector<Byte> src1(batch_len, 0x7A);
  std::vector<Byte> dst1(batch_len, 0);
  std::vector<Byte> src2(batch_len, 0x3C);
  std::vector<Byte> dst2(batch_len, 0);
  resolve_dst_b_ = absl::MakeSpan(dst1);

  Status status1 = Status::kInProgress;
  Status status2 = Status::kInProgress;
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src1.data(), dst1.data(),
                                       src1.size(),
                                       [&](Status s) { status1 = s; }));

  // Deliver the first 4 chunks and stall mid-way through the 4-ACK batch.
  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.HasPendingControl());

  pipe->max_write = 100;
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_TRUE(receiver.IsTxBlocked());
  EXPECT_TRUE(receiver.HasPendingControl());
  EXPECT_EQ(pipe->b_to_a.size(), 100);
  EXPECT_EQ(pipe->b_to_a_writes, 1);

  // Send and receive 4 more chunks while the first control batch is blocked.
  pipe->max_write = Pipe::kDefaultMaxIo;
  resolve_dst_b_ = absl::MakeSpan(dst2);
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src2.data(), dst2.data(),
                                       src2.size(),
                                       [&](Status s) { status2 = s; }));
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_FALSE(has_more);

  // Unblock TX: finishes the in-flight batch and flushes the queued batch.
  receiver.ClearTxBlocked();
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_FALSE(receiver.HasPendingControl());
  EXPECT_EQ(pipe->b_to_a.size(), 2 * kBatchChunks * HeaderUtil::kSize);
  // 1 partial write + 1 completion write for batch 1 + 1 coalesced write for
  // batch 2.
  EXPECT_EQ(pipe->b_to_a_writes, 3);

  ASSERT_TRUE(sender.DriveRx(has_more));
  EXPECT_EQ(status1, Status::kSuccess);
  EXPECT_EQ(status2, Status::kSuccess);
  EXPECT_EQ(dst1, src1);
  EXPECT_EQ(dst2, src2);
}

TEST_F(TcpChannelSessionTest,
       CoalescesControlBatchAheadOfOutgoingDataInSameTurn) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  constexpr size_t kNumChunks = 4;
  const size_t len_ab = kNumChunks * kChunkSize;
  std::vector<Byte> src_ab(len_ab, 0x11);
  std::vector<Byte> dst_ab(len_ab, 0);
  resolve_dst_b_ = absl::MakeSpan(dst_ab);

  std::vector<Byte> src_ba(1024, 0x22);
  std::vector<Byte> dst_ba(src_ba.size(), 0);
  resolve_dst_a_ = absl::MakeSpan(dst_ba);

  Status status_ab = Status::kInProgress;
  Status status_ba = Status::kInProgress;
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src_ab.data(), dst_ab.data(),
                                       src_ab.size(),
                                       [&](Status s) { status_ab = s; }));
  queue_b_.Enqueue(RegisterAndMakePost(tracker_b_, src_ba.data(), dst_ba.data(),
                                       src_ba.size(),
                                       [&](Status s) { status_ba = s; }));

  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.HasPendingControl());

  // One DriveTx turn flushes all 4 ACKs in one write, then sends the outgoing
  // data chunk immediately in the second write.
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_FALSE(receiver.HasPendingControl());
  EXPECT_EQ(pipe->b_to_a_writes, 2);

  Pump(sender, receiver, *pipe);
  EXPECT_EQ(status_ab, Status::kSuccess);
  EXPECT_EQ(status_ba, Status::kSuccess);
  EXPECT_EQ(dst_ab, src_ab);
  EXPECT_EQ(dst_ba, src_ba);
}

TEST_F(TcpChannelSessionTest,
       PartialFailureDefersCallbackUntilSiblingSessionReleasesPost) {
  auto pipe1 = std::make_shared<Pipe>();
  auto pipe2 = std::make_shared<Pipe>();
  // Force both channels to pause mid-write so both hold references to the post.
  pipe1->max_write = 64;
  pipe2->max_write = 64;

  auto sender1 = std::make_unique<TcpChannelSession>(
      std::make_unique<FakeStreamChannel>(pipe1, true), peer_b_, queue_a_,
      tracker_a_, metrics_a_, tracer_a_, /*worker_id=*/0);
  TcpChannelSession sender2(std::make_unique<FakeStreamChannel>(pipe2, true),
                            peer_b_, queue_a_, tracker_a_, metrics_a_,
                            tracer_a_, /*worker_id=*/1);

  std::vector<Byte> src(2 * kChunkSize, 0x5A);
  std::vector<Byte> dst(src.size(), 0);
  Status final_status = Status::kInProgress;
  int callbacks = 0;
  auto qp = RegisterAndMakePost(tracker_a_, src.data(), dst.data(), src.size(),
                                [&](Status s) {
                                  final_status = s;
                                  ++callbacks;
                                });
  queue_a_.Enqueue(std::move(qp));

  bool has_more = false;
  ASSERT_TRUE(sender1->DriveTx(has_more));
  ASSERT_TRUE(sender1->IsTxBlocked());
  ASSERT_TRUE(sender2.DriveTx(has_more));
  ASSERT_TRUE(sender2.IsTxBlocked());

  // Channel 1 fails and is destroyed while channel 2 still holds the post.
  sender1.reset();
  EXPECT_EQ(callbacks, 0);
  EXPECT_EQ(metrics_a_.write.errors.Value(), 1);

  // Once channel 2 finishes writing its chunk and releases the post, the
  // deferred failure callback fires.
  pipe2->max_write = Pipe::kDefaultMaxIo;
  sender2.ClearTxBlocked();
  ASSERT_TRUE(sender2.DriveTx(has_more));
  EXPECT_EQ(callbacks, 1);
  EXPECT_EQ(final_status, Status::kFailure);
  EXPECT_EQ(metrics_a_.write.errors.Value(), 1);
}

TEST_F(TcpChannelSessionTest, ControlOnlyReadAndDataOnlyReplyCompleteRead) {
  std::vector<Byte> src(1024, 0x6C);
  std::vector<Byte> dst(src.size(), 0);
  auto pipe = std::make_shared<Pipe>();

  Status resp_status = Status::kInProgress;
  PeerWorkQueue queue_b;
  PostTracker tracker_b(
      metrics_b_, tracer_b_,
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        resp_status = s;
      },
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(src);
      });

  TcpChannelSession session_a(std::make_unique<FakeStreamChannel>(pipe, true),
                              peer_b_, queue_a_, tracker_a_, metrics_a_,
                              tracer_a_, /*worker_id=*/0);
  TcpChannelSession session_b(std::make_unique<FakeStreamChannel>(pipe, false),
                              peer_a_, queue_b, tracker_b, metrics_b_,
                              tracer_b_, /*worker_id=*/0,
                              [&](PostTracker::ReadReply reply) {
                                ASSERT_EQ(reply.reqs.size(), 1);
                                auto qp = std::make_shared<QueuedPost>();
                                qp->post.handle = reply.state->handle();
                                qp->post.requests = std::move(reply.reqs);
                                qp->req_infos = std::move(reply.req_infos);
                                // Leave `post_info` empty to exercise data-only
                                // TX.
                                qp->state = std::move(reply.state);
                                queue_b.Enqueue(std::move(qp));
                              });

  Status read_status = Status::kInProgress;
  std::vector<Request> read_reqs = {
      {.op = Op::kRead, .laddr = dst.data(), .len = dst.size()}};
  std::vector<RequestInfo> req_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = dst.size(),
      .op = Op::kRead,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  const Handle handle(next_handle_++);
  auto state = tracker_a_.AddInitiator(
      handle, peer_b_, read_reqs, req_infos, [&](Status s) { read_status = s; },
      /*start_mono_us=*/1, TraceContext{});
  ASSERT_TRUE(state.ok());

  auto read_post = std::make_shared<QueuedPost>();
  read_post->post.handle = handle;
  read_post->post.requests = std::move(read_reqs);
  read_post->req_infos = std::move(req_infos);
  read_post->control_only = true;
  read_post->post_info.resize(
      HeaderUtil::PostInfoFrameSize(read_post->req_infos.size()).value());
  ASSERT_TRUE(HeaderUtil::SerializePostInfo(
      handle, peer_a_, read_post->post.metadata, read_post->req_infos,
      absl::MakeSpan(read_post->post_info)));
  read_post->state = std::move(*state);
  queue_a_.Enqueue(std::move(read_post));

  Pump(session_a, session_b, *pipe);

  EXPECT_EQ(read_status, Status::kSuccess);
  EXPECT_EQ(resp_status, Status::kSuccess);
  EXPECT_EQ(dst, src);
}

TEST_F(TcpChannelSessionTest, FailureHeaderFailsInitiatorReadAndRecordsError) {
  std::vector<Byte> dst(256, 0);
  auto pipe = std::make_shared<Pipe>();
  // Leave `resolve_dst_b_` empty so responder rejects the read and sends
  // `FailureHeader`.
  TcpChannelSession session_a(std::make_unique<FakeStreamChannel>(pipe, true),
                              peer_b_, queue_a_, tracker_a_, metrics_a_,
                              tracer_a_, /*worker_id=*/0);
  TcpChannelSession session_b(std::make_unique<FakeStreamChannel>(pipe, false),
                              peer_a_, queue_b_, tracker_b_, metrics_b_,
                              tracer_b_, /*worker_id=*/0);

  Status read_status = Status::kInProgress;
  std::vector<Request> read_reqs = {
      {.op = Op::kRead, .laddr = dst.data(), .len = dst.size()}};
  std::vector<RequestInfo> req_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = dst.size(),
      .op = Op::kRead,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  const Handle handle(next_handle_++);
  auto state = tracker_a_.AddInitiator(
      handle, peer_b_, read_reqs, req_infos, [&](Status s) { read_status = s; },
      /*start_mono_us=*/1, TraceContext{});
  ASSERT_TRUE(state.ok());

  auto read_post = std::make_shared<QueuedPost>();
  read_post->post.handle = handle;
  read_post->post.requests = std::move(read_reqs);
  read_post->req_infos = std::move(req_infos);
  read_post->control_only = true;
  read_post->post_info.resize(
      HeaderUtil::PostInfoFrameSize(read_post->req_infos.size()).value());
  ASSERT_TRUE(HeaderUtil::SerializePostInfo(
      handle, peer_a_, read_post->post.metadata, read_post->req_infos,
      absl::MakeSpan(read_post->post_info)));
  read_post->state = std::move(*state);
  queue_a_.Enqueue(std::move(read_post));

  Pump(session_a, session_b, *pipe);

  EXPECT_EQ(read_status, Status::kFailure);
  EXPECT_EQ(metrics_a_.read.errors.Value(), 1);
}

TEST_F(TcpChannelSessionTest, ResponderReadChunkMismatchSendsFailureHeader) {
  std::vector<Byte> src(256, 0x33);
  std::vector<Byte> dst(256, 0);
  resolve_dst_b_ = absl::MakeSpan(src);
  auto pipe = std::make_shared<Pipe>();

  TcpChannelSession session_a(std::make_unique<FakeStreamChannel>(pipe, true),
                              peer_b_, queue_a_, tracker_a_, metrics_a_,
                              tracer_a_, /*worker_id=*/0);
  TcpChannelSession session_b(std::make_unique<FakeStreamChannel>(pipe, false),
                              peer_a_, queue_b_, tracker_b_, metrics_b_,
                              tracer_b_, /*worker_id=*/0);

  // Register a valid initiator read on A, then send a malformed PostInfo with
  // a mismatched chunk count (3 instead of 1) to B.
  Status read_status = Status::kInProgress;
  std::vector<Request> read_reqs = {
      {.op = Op::kRead, .laddr = dst.data(), .len = dst.size()}};
  std::vector<RequestInfo> valid_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = dst.size(),
      .op = Op::kRead,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  const Handle handle(next_handle_++);
  auto state = tracker_a_.AddInitiator(
      handle, peer_b_, read_reqs, valid_infos,
      [&](Status s) { read_status = s; },
      /*start_mono_us=*/1, TraceContext{});
  ASSERT_TRUE(state.ok());

  std::vector<RequestInfo> bad_infos = valid_infos;
  bad_infos[0].nchunks = 3;
  std::vector<Byte> wire(
      HeaderUtil::PostInfoFrameSize(bad_infos.size()).value());
  ASSERT_TRUE(HeaderUtil::SerializePostInfo(handle, peer_a_, Metadata{},
                                            bad_infos, absl::MakeSpan(wire)));
  pipe->a_to_b.insert(pipe->a_to_b.end(), wire.begin(), wire.end());

  // Release the initiator TX ref since we injected the wire frame directly.
  state->reset();

  Pump(session_a, session_b, *pipe);

  EXPECT_EQ(read_status, Status::kFailure);
  EXPECT_EQ(metrics_a_.read.errors.Value(), 1);
}

TEST_F(TcpChannelSessionTest,
       FailureHeaderFromUnrelatedPeerDoesNotFailWriteOrRead) {
  std::vector<Byte> buf(256, 0);
  Status write_status = Status::kInProgress;
  auto write_qp =
      RegisterAndMakePost(tracker_a_, buf.data(), buf.data(), buf.size(),
                          [&](Status s) { write_status = s; });
  const Handle write_handle = write_qp->post.handle;
  write_qp.reset();

  Status read_status = Status::kInProgress;
  const std::vector<Request> read_reqs = {
      {.op = Op::kRead, .laddr = buf.data(), .len = buf.size()}};
  const std::vector<RequestInfo> read_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = buf.size(),
      .op = Op::kRead,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  const Handle read_handle(next_handle_++);
  auto read_state = tracker_a_.AddInitiator(
      read_handle, peer_b_, read_reqs, read_infos,
      [&](Status s) { read_status = s; },
      /*start_mono_us=*/1, TraceContext{});
  ASSERT_TRUE(read_state.ok());
  read_state->reset();

  // Connect a session for an unrelated peer and inject FailureHeaders targeting
  // peer_b_'s write and read handles.
  const PeerId peer_c = Endpoint::Create("127.0.0.1:10003");
  auto pipe = std::make_shared<Pipe>();
  PeerWorkQueue queue_c;
  TcpChannelSession session_c(std::make_unique<FakeStreamChannel>(pipe, true),
                              peer_c, queue_c, tracker_a_, metrics_a_,
                              tracer_a_, /*worker_id=*/0);
  for (Handle target : {write_handle, read_handle}) {
    FailureHeader failure = {};
    failure.opcode = Opcode::kFailure;
    failure.handle = target;
    failure.len = 0;
    const std::string wire = HeaderUtil::Serialize(failure);
    pipe->b_to_a.insert(pipe->b_to_a.end(), wire.begin(), wire.end());
  }

  bool has_more = false;
  ASSERT_TRUE(session_c.DriveRx(has_more));
  EXPECT_EQ(write_status, Status::kInProgress);
  EXPECT_EQ(read_status, Status::kInProgress);
  EXPECT_EQ(metrics_a_.write.errors.Value(), 0);
  EXPECT_EQ(metrics_a_.read.errors.Value(), 0);
}

TEST_F(TcpChannelSessionTest, DrainsDuplicatePostInfoWithoutDeserializing) {
  // Use >64 KiB PostInfo (600 * 128 B = 76.8 KiB) so draining spans multiple
  // scratch-buffer reads before the immediately following DataHeader.
  constexpr size_t kNumReqs = 600;
  constexpr size_t kReqLen = 64;
  std::vector<Byte> src(kReqLen, 0xAB);
  std::vector<Byte> dst(kReqLen, 0);
  int resolve_calls = 0;

  PostTracker tracker_b(
      metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        ++resolve_calls;
        return absl::MakeSpan(dst);
      });

  const Handle handle(777);
  std::vector<RequestInfo> infos;
  infos.reserve(kNumReqs);
  for (size_t i = 0; i < kNumReqs; ++i) {
    infos.push_back(RequestInfo{
        .reqid = ReqId(i + 1),
        .nchunks = 1,
        .raddr = addr_t(0),
        .total_len = kReqLen,
        .op = Op::kWrite,
        .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
    });
  }
  ASSERT_TRUE(
      tracker_b.AddResponder(peer_a_, handle, infos, Metadata{}, 0).accepted);
  EXPECT_EQ(resolve_calls, static_cast<int>(kNumReqs));

  // Build a duplicate PostInfo frame whose payload is deliberately corrupted
  // (0xFF) followed by a valid DataHeader + payload for req 1. Because
  // `(peer_a_, handle)` is already registered, `onPostInfoHeader` must drain
  // the payload without deserializing (no FailureHeader) and then receive data.
  PostInfoHeader dup_hdr = {};
  dup_hdr.opcode = Opcode::kPostInfo;
  dup_hdr.handle = handle;
  dup_hdr.len = static_cast<uint32_t>(kNumReqs * kSerializedRequestInfoSize);
  dup_hdr.peer = peer_a_;
  const std::string dup_hdr_wire = HeaderUtil::Serialize(dup_hdr);

  DataHeader data_hdr = {};
  data_hdr.opcode = Opcode::kData;
  data_hdr.handle = handle;
  data_hdr.len = kReqLen;
  data_hdr.reqid = ReqId(1);
  data_hdr.index = chunk_t(0);
  data_hdr.byte_offset = 0;
  const std::string data_hdr_wire = HeaderUtil::Serialize(data_hdr);

  auto pipe = std::make_shared<Pipe>();
  pipe->a_to_b.insert(pipe->a_to_b.end(), dup_hdr_wire.begin(),
                      dup_hdr_wire.end());
  pipe->a_to_b.insert(pipe->a_to_b.end(), dup_hdr.len, 0xFF);
  pipe->a_to_b.insert(pipe->a_to_b.end(), data_hdr_wire.begin(),
                      data_hdr_wire.end());
  pipe->a_to_b.insert(pipe->a_to_b.end(), src.begin(), src.end());

  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);
  bool has_more = false;
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.DriveTx(has_more));

  // Only the data ACK was sent (no FailureHeader), resolve_cb was not called
  // again, and the data chunk following the drained PostInfo landed intact.
  EXPECT_EQ(resolve_calls, static_cast<int>(kNumReqs));
  EXPECT_EQ(dst, src);
  ASSERT_EQ(pipe->b_to_a.size(), HeaderUtil::kSize);
  const std::string ack_wire(pipe->b_to_a.begin(), pipe->b_to_a.end());
  DataHeader ack = {};
  ASSERT_TRUE(HeaderUtil::Deserialize(ack_wire, ack));
  EXPECT_TRUE(ack.IsAck());
  EXPECT_EQ(ack.handle, handle);
  EXPECT_EQ(ack.reqid, ReqId(1));
}

TEST_F(TcpChannelSessionTest,
       SkipsDeserializeWhenSiblingRegistersWhileReadingPostInfo) {
  std::vector<Byte> dst(64, 0);
  PostTracker tracker_b(
      metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(dst);
      });

  const Handle handle(888);
  const std::vector<RequestInfo> infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = dst.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};

  // Channel 2 reads the PostInfoHeader before channel 1 registers, so it
  // enters ReadingPostInfo. Inject corrupt payload bytes so deserialization
  // would fail if attempted.
  PostInfoHeader hdr = {};
  hdr.opcode = Opcode::kPostInfo;
  hdr.handle = handle;
  hdr.len = kSerializedRequestInfoSize;
  hdr.peer = peer_a_;
  const std::string hdr_wire = HeaderUtil::Serialize(hdr);

  auto pipe = std::make_shared<Pipe>();
  pipe->a_to_b.insert(pipe->a_to_b.end(), hdr_wire.begin(), hdr_wire.end());
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/2);

  bool has_more = false;
  ASSERT_TRUE(receiver.DriveRx(has_more));

  // Sibling channel commits registration before channel 2 receives the payload.
  ASSERT_TRUE(
      tracker_b.AddResponder(peer_a_, handle, infos, Metadata{}, 0).accepted);

  pipe->a_to_b.insert(pipe->a_to_b.end(), hdr.len, 0xFF);
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_FALSE(receiver.HasPendingControl());
}

TEST_F(TcpChannelSessionTest, DrainsDuplicateFailedPostInfoAndSendsFailure) {
  int recv_failures = 0;
  PostTracker tracker_b(
      metrics_b_, tracer_b_,
      [&](Status s, const Metadata&, absl::Span<const Metadata>) {
        if (s == Status::kFailure) ++recv_failures;
      },
      [](const Metadata&, const Metadata&) -> absl::Span<Byte> { return {}; });

  const Handle handle(999);
  const std::vector<RequestInfo> infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = 64,
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  ASSERT_FALSE(
      tracker_b.AddResponder(peer_a_, handle, infos, Metadata{}, 0).accepted);
  EXPECT_EQ(recv_failures, 1);

  PostInfoHeader hdr = {};
  hdr.opcode = Opcode::kPostInfo;
  hdr.handle = handle;
  hdr.len = kSerializedRequestInfoSize;
  hdr.peer = peer_a_;
  const std::string hdr_wire = HeaderUtil::Serialize(hdr);

  auto pipe = std::make_shared<Pipe>();
  pipe->a_to_b.insert(pipe->a_to_b.end(), hdr_wire.begin(), hdr_wire.end());
  pipe->a_to_b.insert(pipe->a_to_b.end(), hdr.len, 0xFF);

  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/3);
  bool has_more = false;
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.DriveTx(has_more));

  // Failure callback fired only once, while sibling channel still gets a
  // FailureHeader back.
  EXPECT_EQ(recv_failures, 1);
  ASSERT_EQ(pipe->b_to_a.size(), HeaderUtil::kSize);
  const std::string failure_wire(pipe->b_to_a.begin(), pipe->b_to_a.end());
  FailureHeader failure = {};
  ASSERT_TRUE(HeaderUtil::Deserialize(failure_wire, failure));
  EXPECT_EQ(failure.handle, handle);
}

TEST_F(TcpChannelSessionTest, DrainingClosesOnTruncatedEof) {
  std::vector<Byte> dst(64, 0);
  PostTracker tracker_b(
      metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(dst);
      });

  const Handle handle(1001);
  const std::vector<RequestInfo> infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = dst.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  ASSERT_TRUE(
      tracker_b.AddResponder(peer_a_, handle, infos, Metadata{}, 0).accepted);

  PostInfoHeader dup_hdr = {};
  dup_hdr.opcode = Opcode::kPostInfo;
  dup_hdr.handle = handle;
  dup_hdr.len = kSerializedRequestInfoSize;
  dup_hdr.peer = peer_a_;
  const std::string hdr_wire = HeaderUtil::Serialize(dup_hdr);

  auto pipe = std::make_shared<Pipe>();
  pipe->a_to_b.insert(pipe->a_to_b.end(), hdr_wire.begin(), hdr_wire.end());
  // Only half of the duplicate PostInfo payload arrives before EOF.
  pipe->a_to_b.insert(pipe->a_to_b.end(), dup_hdr.len / 2, 0xAB);

  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/4);
  bool has_more = false;
  EXPECT_FALSE(receiver.DriveRx(has_more, /*peer_closed=*/true));
}

}  // namespace
}  // namespace peregrine::internal::engine2
