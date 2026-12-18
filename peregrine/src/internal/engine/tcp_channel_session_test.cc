#include "peregrine/src/internal/engine/tcp_channel_session.h"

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
#include "peregrine/src/internal/engine/active_post.h"
#include "peregrine/src/internal/engine/peer_work_queue.h"
#include "peregrine/src/internal/engine/post.h"
#include "peregrine/src/internal/engine/post_tracker.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_event.h"
#include "peregrine/src/internal/trace/trace_recorder.h"

namespace peregrine::internal::testing {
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
        resolve_a_(
            [this](const Metadata&, const Metadata&) -> absl::Span<Byte> {
              return resolve_dst_a_;
            }),
        resolve_b_(
            [this](const Metadata&, const Metadata&) -> absl::Span<Byte> {
              return resolve_dst_b_;
            }),
        tracker_a_(peer_b_, metrics_a_, tracer_a_, /*recv_cb=*/nullptr,
                   &resolve_a_),
        tracker_b_(peer_a_, metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
                   &resolve_b_) {}

  std::shared_ptr<ActivePost> RegisterAndMakePost(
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
    const Handle handle(next_handle_++);
    auto state = tracker.AddInitiator(handle, reqs, req_infos,
                                      std::move(on_complete),
                                      /*start_mono_us=*/0, trace_ctx);
    EXPECT_TRUE(state.ok());
    if (!state.ok()) return nullptr;
    std::vector<Byte> post_info(
        HeaderUtil::PostInfoFrameSize(req_infos.size()).value());
    EXPECT_TRUE(HeaderUtil::SerializePostInfo((*state)->handle(), local_peer,
                                              Metadata{}, req_infos,
                                              absl::MakeSpan(post_info)));
    (*state)->SetPostInfo(std::move(post_info));
    return std::move(*state);
  }

  std::shared_ptr<ActivePost> RegisterMultiRequestPost(
      PostTracker& tracker, Byte* src, Byte* dst, size_t num_reqs,
      size_t req_len, ActivePost::OnDone on_complete = nullptr) {
    const uint32_t nchunks =
        static_cast<uint32_t>((req_len - 1) / kChunkSize + 1);
    std::vector<Request> reqs;
    std::vector<RequestInfo> req_infos;
    reqs.reserve(num_reqs);
    req_infos.reserve(num_reqs);
    for (size_t i = 0; i < num_reqs; ++i) {
      Metadata meta = {};
      meta[0] = static_cast<uint8_t>(i);
      reqs.push_back(Request{
          .op = Op::kWrite,
          .laddr = src + i * req_len,
          .raddr = dst != nullptr ? dst + i * req_len : nullptr,
          .len = req_len,
          .metadata = meta,
      });
      req_infos.push_back(RequestInfo{
          .reqid = ReqId(static_cast<ReqId::ValueType>(i + 1)),
          .nchunks = nchunks,
          .raddr = addr_t(0),
          .total_len = req_len,
          .op = Op::kWrite,
          .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
          .metadata = meta,
      });
    }
    const PeerId& local_peer = &tracker == &tracker_a_ ? peer_a_ : peer_b_;
    const Handle handle(next_handle_++);
    auto state = tracker.AddInitiator(handle, reqs, req_infos,
                                      std::move(on_complete),
                                      /*start_mono_us=*/0, TraceContext{});
    EXPECT_TRUE(state.ok());
    if (!state.ok()) return nullptr;
    std::vector<Byte> post_info(
        HeaderUtil::PostInfoFrameSize(req_infos.size()).value());
    EXPECT_TRUE(HeaderUtil::SerializePostInfo((*state)->handle(), local_peer,
                                              Metadata{}, req_infos,
                                              absl::MakeSpan(post_info)));
    (*state)->SetPostInfo(std::move(post_info));
    return std::move(*state);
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
  ResolveAddrCallback resolve_a_;
  ResolveAddrCallback resolve_b_;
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
  auto post = RegisterAndMakePost(tracker_a_, src.data(), dst.data(), len,
                                  [&](Status s) { done_status = s; });
  const Handle handle = post->handle();
  queue_a_.Enqueue(std::move(post));

  Pump(sender, receiver, *pipe);

  EXPECT_EQ(done_status, Status::kSuccess);
  EXPECT_EQ(dst, src);
  EXPECT_EQ(metrics_a_.write.bytes.Value(), len);
  EXPECT_EQ(metrics_a_.write.errors.Value(), 0);
  // Completed responder tracker entry must be evicted.
  EXPECT_FALSE(tracker_b_.Fail(handle, /*is_initiator=*/false));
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
      tracker_b_.AddResponder(Handle(5), reqs, {}, /*start_us=*/0).ok());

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

TEST_F(TcpChannelSessionTest, DestructionReleasesInFlightPostWithoutFailingIt) {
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
  // Session destruction alone does not fail the post; peer teardown fails it
  // once all channels for the peer have closed.
  EXPECT_EQ(done_status, Status::kInProgress);
  EXPECT_EQ(metrics_a_.write.errors.Value(), 0);

  tracker_a_.FailAll();
  EXPECT_EQ(done_status, Status::kFailure);
  EXPECT_EQ(metrics_a_.write.errors.Value(), 1);
}

TEST_F(TcpChannelSessionTest, DriveRxYieldsAtReadBudget) {
  constexpr size_t kNumReqs = 20;
  constexpr size_t kReqLen = 64;
  std::vector<Byte> src(kNumReqs * kReqLen, 0x41);
  std::vector<Byte> dst(src.size(), 0);

  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata& req_meta)
      -> absl::Span<Byte> {
    return absl::MakeSpan(dst.data() + req_meta[0] * kReqLen, kReqLen);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
                        &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  // Queue 20 small data frames (PostInfo + 20 Data = 42 steps > kReadBudget =
  // 32, while total payload bytes remain well below kReadByteBudget).
  queue_a_.Enqueue(RegisterMultiRequestPost(tracker_a_, src.data(), dst.data(),
                                            kNumReqs, kReqLen));
  bool has_more = false;
  do {
    ASSERT_TRUE(sender.DriveTx(has_more));
  } while (has_more);

  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_FALSE(pipe->a_to_b.empty());

  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_TRUE(pipe->a_to_b.empty());
  EXPECT_EQ(dst, src);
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
  auto post = RegisterAndMakePost(
      tracker_a_, src.data(), dst.data(), src.size(),
      [&](Status s) { done_status = s; }, TraceContext(/*is_traced=*/true));
  const Handle handle = post->handle();
  queue_a_.Enqueue(std::move(post));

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
      tracker_b_.AddResponder(Handle(66), reqs, {}, /*start_us=*/0).ok());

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
    auto acq = tracker_b_.AcquireRxChunk(dup);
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
  constexpr size_t kNumChunks = 8;
  constexpr size_t kChunkLen = 64 * 1024;
  const size_t len = kNumChunks * kChunkLen;
  std::vector<Byte> src(len);
  for (size_t i = 0; i < len; ++i) src[i] = static_cast<Byte>(i * 17 + 3);
  std::vector<Byte> dst(len, 0);

  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata& req_meta)
      -> absl::Span<Byte> {
    return absl::MakeSpan(dst.data() + req_meta[0] * kChunkLen, kChunkLen);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
                        &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  Status done_status = Status::kInProgress;
  queue_a_.Enqueue(
      RegisterMultiRequestPost(tracker_a_, src.data(), dst.data(), kNumChunks,
                               kChunkLen, [&](Status s) { done_status = s; }));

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
  constexpr size_t kBatchChunks = 4;
  constexpr size_t kChunkLen = 64 * 1024;
  const size_t batch_len = kBatchChunks * kChunkLen;
  std::vector<Byte> src1(batch_len, 0x7A);
  std::vector<Byte> dst1(batch_len, 0);
  std::vector<Byte> src2(batch_len, 0x3C);
  std::vector<Byte> dst2(batch_len, 0);
  Byte* active_dst = dst1.data();

  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata& req_meta)
      -> absl::Span<Byte> {
    return absl::MakeSpan(active_dst + req_meta[0] * kChunkLen, kChunkLen);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
                        &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  Status status1 = Status::kInProgress;
  Status status2 = Status::kInProgress;
  queue_a_.Enqueue(RegisterMultiRequestPost(
      tracker_a_, src1.data(), dst1.data(), kBatchChunks, kChunkLen,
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
  active_dst = dst2.data();
  queue_a_.Enqueue(RegisterMultiRequestPost(
      tracker_a_, src2.data(), dst2.data(), kBatchChunks, kChunkLen,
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
  constexpr size_t kNumChunks = 4;
  constexpr size_t kChunkLen = 64 * 1024;
  const size_t len_ab = kNumChunks * kChunkLen;
  std::vector<Byte> src_ab(len_ab, 0x11);
  std::vector<Byte> dst_ab(len_ab, 0);

  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata& req_meta)
      -> absl::Span<Byte> {
    return absl::MakeSpan(dst_ab.data() + req_meta[0] * kChunkLen, kChunkLen);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
                        &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  std::vector<Byte> src_ba(1024, 0x22);
  std::vector<Byte> dst_ba(src_ba.size(), 0);
  resolve_dst_a_ = absl::MakeSpan(dst_ba);

  Status status_ab = Status::kInProgress;
  Status status_ba = Status::kInProgress;
  queue_a_.Enqueue(RegisterMultiRequestPost(
      tracker_a_, src_ab.data(), dst_ab.data(), kNumChunks, kChunkLen,
      [&](Status s) { status_ab = s; }));
  queue_b_.Enqueue(RegisterAndMakePost(tracker_b, src_ba.data(), dst_ba.data(),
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

  // Channel 1 is destroyed and peer teardown fails the post while channel 2
  // still holds a reference; the callback stays deferred until channel 2 drops
  // its reference.
  sender1.reset();
  tracker_a_.FailAll();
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
  RecvPostCallback recv_b = [&](Status s, const Metadata&,
                                absl::Span<const Metadata>) { resp_status = s; };
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(src);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, &recv_b, &resolve_b);
  PeerWorkQueue queue_b;

  TcpChannelSession session_a(std::make_unique<FakeStreamChannel>(pipe, true),
                              peer_b_, queue_a_, tracker_a_, metrics_a_,
                              tracer_a_, /*worker_id=*/0);
  TcpChannelSession session_b(std::make_unique<FakeStreamChannel>(pipe, false),
                              peer_a_, queue_b, tracker_b, metrics_b_,
                              tracer_b_, /*worker_id=*/0,
                              [&](std::shared_ptr<ActivePost> post) {
                                ASSERT_EQ(post->reqs().size(), 1);
                                // Leave `post_info` empty to exercise data-only
                                // TX.
                                queue_b.Enqueue(std::move(post));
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
      handle, read_reqs, req_infos, [&](Status s) { read_status = s; },
      /*start_mono_us=*/1, TraceContext{});
  ASSERT_TRUE(state.ok());

  std::vector<Byte> post_info(
      HeaderUtil::PostInfoFrameSize(req_infos.size()).value());
  ASSERT_TRUE(HeaderUtil::SerializePostInfo(
      handle, peer_a_, Metadata{}, req_infos, absl::MakeSpan(post_info)));
  (*state)->SetPostInfo(std::move(post_info));
  queue_a_.Enqueue(std::move(*state));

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
      handle, read_reqs, req_infos, [&](Status s) { read_status = s; },
      /*start_mono_us=*/1, TraceContext{});
  ASSERT_TRUE(state.ok());

  std::vector<Byte> post_info(
      HeaderUtil::PostInfoFrameSize(req_infos.size()).value());
  ASSERT_TRUE(HeaderUtil::SerializePostInfo(
      handle, peer_a_, Metadata{}, req_infos, absl::MakeSpan(post_info)));
  (*state)->SetPostInfo(std::move(post_info));
  queue_a_.Enqueue(std::move(*state));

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
      handle, read_reqs, valid_infos, [&](Status s) { read_status = s; },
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
  auto write_post =
      RegisterAndMakePost(tracker_a_, buf.data(), buf.data(), buf.size(),
                          [&](Status s) { write_status = s; });
  const Handle write_handle = write_post->handle();
  write_post.reset();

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
      read_handle, read_reqs, read_infos, [&](Status s) { read_status = s; },
      /*start_mono_us=*/1, TraceContext{});
  ASSERT_TRUE(read_state.ok());
  read_state->reset();

  // Connect a session for an unrelated peer and inject FailureHeaders targeting
  // peer_b_'s write and read handles.
  const PeerId peer_c = Endpoint::Create("127.0.0.1:10003");
  auto pipe = std::make_shared<Pipe>();
  PostTracker tracker_c(peer_c, metrics_a_, tracer_a_);
  PeerWorkQueue queue_c;
  TcpChannelSession session_c(std::make_unique<FakeStreamChannel>(pipe, true),
                              peer_c, queue_c, tracker_c, metrics_a_,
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

  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata&) -> absl::Span<Byte> {
    ++resolve_calls;
    return absl::MakeSpan(dst);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
                        &resolve_b);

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
  ASSERT_TRUE(tracker_b.AddResponder(handle, infos, Metadata{}, 0).ok());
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
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
                        &resolve_b);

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
  ASSERT_TRUE(tracker_b.AddResponder(handle, infos, Metadata{}, 0).ok());

  pipe->a_to_b.insert(pipe->a_to_b.end(), hdr.len, 0xFF);
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_FALSE(receiver.HasPendingControl());
}

TEST_F(TcpChannelSessionTest, DrainsDuplicateFailedPostInfoAndSendsFailure) {
  int recv_failures = 0;
  RecvPostCallback recv_b = [&](Status s, const Metadata&,
                                absl::Span<const Metadata>) {
    if (s == Status::kFailure) ++recv_failures;
  };
  ResolveAddrCallback resolve_b = [](const Metadata&,
                                     const Metadata&) -> absl::Span<Byte> {
    return {};
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, &recv_b, &resolve_b);

  const Handle handle(999);
  const std::vector<RequestInfo> infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = 64,
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  ASSERT_FALSE(tracker_b.AddResponder(handle, infos, Metadata{}, 0).ok());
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
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
                        &resolve_b);

  const Handle handle(1001);
  const std::vector<RequestInfo> infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = dst.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  ASSERT_TRUE(tracker_b.AddResponder(handle, infos, Metadata{}, 0).ok());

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

TEST_F(TcpChannelSessionTest, DefersRxCompletionUntilAckBatchFlushes) {
  std::vector<Byte> src(1024, 0x4E);
  std::vector<Byte> dst(src.size(), 0);
  Status recv_status = Status::kInProgress;
  RecvPostCallback recv_b = [&](Status s, const Metadata&,
                                absl::Span<const Metadata>) { recv_status = s; };
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, &recv_b, &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  auto post =
      RegisterAndMakePost(tracker_a_, src.data(), dst.data(), src.size());
  const Handle handle = post->handle();
  queue_a_.Enqueue(std::move(post));

  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_EQ(dst, src);
  EXPECT_TRUE(receiver.HasPendingControl());
  EXPECT_EQ(recv_status, Status::kInProgress);

  // Partial ACK write leaves completion deferred until the full ACK flushes.
  pipe->max_write = 16;
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_TRUE(receiver.IsTxBlocked());
  EXPECT_EQ(recv_status, Status::kInProgress);

  pipe->max_write = Pipe::kDefaultMaxIo;
  receiver.ClearTxBlocked();
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_FALSE(receiver.HasPendingControl());
  EXPECT_EQ(recv_status, Status::kSuccess);
  EXPECT_FALSE(tracker_b.Fail(handle, /*is_initiator=*/false));
}

TEST_F(TcpChannelSessionTest,
       DestructionDropsQueuedRxAcksWithoutCompletingOrFailingPosts) {
  std::vector<Byte> src1(2 * kChunkSize, 0x3D);
  std::vector<Byte> dst1(src1.size(), 0);
  std::vector<Byte> src2(1024, 0x5E);
  std::vector<Byte> dst2(src2.size(), 0);
  std::vector<Status> recv_statuses;
  absl::Span<Byte> active_dst = absl::MakeSpan(dst1);
  RecvPostCallback recv_b = [&](Status s, const Metadata&,
                                absl::Span<const Metadata>) {
    recv_statuses.push_back(s);
  };
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata&) -> absl::Span<Byte> {
    return active_dst;
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, &recv_b, &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  auto post1 =
      RegisterAndMakePost(tracker_a_, src1.data(), dst1.data(), src1.size());
  const Handle handle1 = post1->handle();
  queue_a_.Enqueue(std::move(post1));

  Handle handle2 = kInvalidHandle;
  {
    TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                               peer_a_, queue_b_, tracker_b, metrics_b_,
                               tracer_b_, /*worker_id=*/1);
    // Deliver post 1 (2 chunks) and stall mid-way through writing its 2-ACK
    // batch so post 1 sits in the in-flight control batch.
    bool has_more = false;
    pipe->max_write = 3 * kChunkSize;
    do {
      ASSERT_TRUE(sender.DriveTx(has_more));
    } while (has_more);
    pipe->max_read = 3 * kChunkSize;
    ASSERT_TRUE(receiver.DriveRx(has_more));
    pipe->max_write = 16;
    ASSERT_TRUE(receiver.DriveTx(has_more));
    ASSERT_TRUE(receiver.IsTxBlocked());

    // Deliver post 2 while TX is blocked so post 2 sits in the pending control
    // batch, then fail the ACK write.
    active_dst = absl::MakeSpan(dst2);
    auto post2 =
        RegisterAndMakePost(tracker_a_, src2.data(), dst2.data(), src2.size());
    handle2 = post2->handle();
    queue_a_.Enqueue(std::move(post2));
    pipe->max_write = Pipe::kDefaultMaxIo;
    ASSERT_TRUE(sender.DriveTx(has_more));
    ASSERT_TRUE(receiver.DriveRx(has_more));
    EXPECT_THAT(recv_statuses, IsEmpty());

    pipe->fail_write = true;
    receiver.ClearTxBlocked();
    EXPECT_FALSE(receiver.DriveTx(has_more));
    EXPECT_THAT(recv_statuses, IsEmpty());
  }

  // Session destruction drops queued ACK references without firing kSuccess or
  // prematurely failing the RX posts; peer teardown fails both cleanly.
  EXPECT_THAT(recv_statuses, IsEmpty());
  tracker_b.FailAll();
  EXPECT_THAT(recv_statuses, ElementsAre(Status::kFailure, Status::kFailure));
  EXPECT_FALSE(tracker_b.Fail(handle1, /*is_initiator=*/false));
  EXPECT_FALSE(tracker_b.Fail(handle2, /*is_initiator=*/false));
}

TEST_F(TcpChannelSessionTest, MultiChannelRxCompletionWaitsForAllAckFlushes) {
  const size_t len = 2 * kChunkSize;
  std::vector<Byte> src(len, 0x6A);
  std::vector<Byte> dst(len, 0);
  Status recv_status = Status::kInProgress;
  RecvPostCallback recv_b = [&](Status s, const Metadata&,
                                absl::Span<const Metadata>) { recv_status = s; };
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, &recv_b, &resolve_b);

  auto pipe1 = std::make_shared<Pipe>();
  auto pipe2 = std::make_shared<Pipe>();
  TcpChannelSession sender1(std::make_unique<FakeStreamChannel>(pipe1, true),
                            peer_b_, queue_a_, tracker_a_, metrics_a_,
                            tracer_a_, /*worker_id=*/0);
  TcpChannelSession sender2(std::make_unique<FakeStreamChannel>(pipe2, true),
                            peer_b_, queue_a_, tracker_a_, metrics_a_,
                            tracer_a_, /*worker_id=*/1);
  TcpChannelSession receiver1(std::make_unique<FakeStreamChannel>(pipe1, false),
                              peer_a_, queue_b_, tracker_b, metrics_b_,
                              tracer_b_, /*worker_id=*/2);
  TcpChannelSession receiver2(std::make_unique<FakeStreamChannel>(pipe2, false),
                              peer_a_, queue_b_, tracker_b, metrics_b_,
                              tracer_b_, /*worker_id=*/3);

  queue_a_.Enqueue(
      RegisterAndMakePost(tracker_a_, src.data(), dst.data(), src.size()));

  // Pull one chunk on each sender channel by pausing sender1 mid-chunk first.
  pipe1->max_write = 64;
  bool has_more = false;
  ASSERT_TRUE(sender1.DriveTx(has_more));
  ASSERT_TRUE(sender1.IsTxBlocked());
  ASSERT_TRUE(sender2.DriveTx(has_more));
  pipe1->max_write = Pipe::kDefaultMaxIo;
  sender1.ClearTxBlocked();
  ASSERT_TRUE(sender1.DriveTx(has_more));

  ASSERT_TRUE(receiver1.DriveRx(has_more));
  ASSERT_TRUE(receiver2.DriveRx(has_more));
  EXPECT_EQ(dst, src);
  EXPECT_EQ(recv_status, Status::kInProgress);

  // Flushing only receiver2's ACK must not complete the post yet.
  ASSERT_TRUE(receiver2.DriveTx(has_more));
  EXPECT_EQ(recv_status, Status::kInProgress);

  // Flushing receiver1's ACK completes the final pending chunk.
  ASSERT_TRUE(receiver1.DriveTx(has_more));
  EXPECT_EQ(recv_status, Status::kSuccess);
}

TEST_F(TcpChannelSessionTest, DriveTxYieldsAtByteBudget) {
  auto pipe = std::make_shared<Pipe>();
  pipe->max_write = 4 * kChunkSize;
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  const size_t len = 3 * kChunkSize;
  std::vector<Byte> src(len, 0x2B);
  std::vector<Byte> dst(len, 0);
  resolve_dst_b_ = absl::MakeSpan(dst);
  Status done_status = Status::kInProgress;
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src.data(), dst.data(), len,
                                       [&](Status s) { done_status = s; }));

  // Each DriveTx turn sends one full chunk (2 MiB) and yields without blocking.
  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_FALSE(sender.IsTxBlocked());
  EXPECT_EQ(metrics_a_.write.bytes.Value(), kChunkSize);

  ASSERT_TRUE(sender.DriveTx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_EQ(metrics_a_.write.bytes.Value(), 2 * kChunkSize);

  ASSERT_TRUE(sender.DriveTx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_EQ(metrics_a_.write.bytes.Value(), 3 * kChunkSize);

  ASSERT_TRUE(sender.DriveTx(has_more));
  EXPECT_FALSE(has_more);

  Pump(sender, receiver, *pipe);
  EXPECT_EQ(done_status, Status::kSuccess);
  EXPECT_EQ(dst, src);
}

TEST_F(TcpChannelSessionTest, DriveTxYieldsAtFrameBudgetForSmallFrames) {
  constexpr size_t kNumReqs = 20;
  constexpr size_t kReqLen = 64;
  std::vector<Byte> src(kNumReqs * kReqLen, 0x41);
  std::vector<Byte> dst(src.size(), 0);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  queue_a_.Enqueue(RegisterMultiRequestPost(tracker_a_, src.data(), dst.data(),
                                            kNumReqs, kReqLen));

  // Total payload (1280 B) is well under the byte cap, so DriveTx yields at the
  // 16-frame cap and sends the remaining 4 frames on the next turn.
  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_EQ(metrics_a_.write.bytes.Value(), 16 * kReqLen);

  ASSERT_TRUE(sender.DriveTx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_EQ(metrics_a_.write.bytes.Value(), kNumReqs * kReqLen);
}

TEST_F(TcpChannelSessionTest, DriveTxControlBatchDoesNotConsumeDataByteBudget) {
  auto pipe = std::make_shared<Pipe>();
  pipe->max_write = 3 * kChunkSize;
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  std::vector<Byte> src_ab(1024, 0x11);
  std::vector<Byte> dst_ab(src_ab.size(), 0);
  resolve_dst_b_ = absl::MakeSpan(dst_ab);

  std::vector<Byte> src_ba(kChunkSize, 0x22);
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

  // Flushing the queued ACK batch leaves the full 2 MiB data budget available
  // for the outgoing chunk in the same DriveTx turn.
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_FALSE(receiver.HasPendingControl());
  EXPECT_EQ(metrics_b_.write.bytes.Value(), kChunkSize);
  EXPECT_EQ(pipe->b_to_a_writes, 2);

  Pump(sender, receiver, *pipe);
  EXPECT_EQ(status_ab, Status::kSuccess);
  EXPECT_EQ(status_ba, Status::kSuccess);
  EXPECT_EQ(dst_ab, src_ab);
  EXPECT_EQ(dst_ba, src_ba);
}

TEST_F(TcpChannelSessionTest, DriveRxYieldsAtByteBudget) {
  auto pipe = std::make_shared<Pipe>();
  pipe->max_write = 4 * kChunkSize;
  pipe->max_read = 4 * kChunkSize;
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  const size_t len = 3 * kChunkSize;
  std::vector<Byte> src(len);
  for (size_t i = 0; i < len; ++i) src[i] = static_cast<Byte>((i * 29) & 0xff);
  std::vector<Byte> dst(len, 0);
  resolve_dst_b_ = absl::MakeSpan(dst);

  Status done_status = Status::kInProgress;
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src.data(), dst.data(), len,
                                       [&](Status s) { done_status = s; }));

  // Buffer all 3 chunks (6 MiB) in the pipe before driving RX.
  bool has_more = false;
  do {
    ASSERT_TRUE(sender.DriveTx(has_more));
  } while (has_more);

  // First DriveRx reads 2 chunks (4 MiB byte budget) and yields with chunk 3
  // still buffered in the pipe.
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_EQ(pipe->a_to_b.size(), HeaderUtil::kSize + kChunkSize);
  EXPECT_TRUE(receiver.HasPendingControl());

  // Second DriveRx finishes chunk 3 and drains the pipe.
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_TRUE(pipe->a_to_b.empty());

  Pump(sender, receiver, *pipe);
  EXPECT_EQ(done_status, Status::kSuccess);
  EXPECT_EQ(dst, src);
}

TEST_F(TcpChannelSessionTest,
       DriveTxControlBatchDoesNotConsumeDataFrameBudget) {
  constexpr size_t kNumReqs = 20;
  constexpr size_t kReqLen = 64;
  std::vector<Byte> src_ab(128, 0x11);
  std::vector<Byte> dst_ab(src_ab.size(), 0);
  resolve_dst_b_ = absl::MakeSpan(dst_ab);

  std::vector<Byte> src_ba(kNumReqs * kReqLen, 0x22);
  std::vector<Byte> dst_ba(src_ba.size(), 0);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src_ab.data(), dst_ab.data(),
                                       src_ab.size()));
  queue_b_.Enqueue(RegisterMultiRequestPost(tracker_b_, src_ba.data(),
                                            dst_ba.data(), kNumReqs, kReqLen));

  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.HasPendingControl());

  // Flushing the queued ACK batch does not consume any of the 16 data-frame
  // slots in the same DriveTx turn.
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_FALSE(receiver.HasPendingControl());
  EXPECT_EQ(metrics_b_.write.bytes.Value(), 16 * kReqLen);
  EXPECT_EQ(pipe->b_to_a_writes, 17);

  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_EQ(metrics_b_.write.bytes.Value(), kNumReqs * kReqLen);
}

TEST_F(TcpChannelSessionTest,
       DriveTxFlushesQueuedControlAfterFinishingPartialDataChunk) {
  auto pipe = std::make_shared<Pipe>();
  pipe->max_write = 3 * kChunkSize;
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  std::vector<Byte> src_ab(256, 0x11);
  std::vector<Byte> dst_ab(src_ab.size(), 0);
  resolve_dst_b_ = absl::MakeSpan(dst_ab);

  std::vector<Byte> src_ba(kChunkSize, 0x22);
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

  // Stall receiver mid-way through a full 2 MiB chunk.
  bool has_more = false;
  pipe->max_write = 128;
  ASSERT_TRUE(receiver.DriveTx(has_more));
  ASSERT_TRUE(receiver.IsTxBlocked());

  // Deliver incoming data so receiver queues an ACK while the chunk is stalled.
  pipe->max_write = 3 * kChunkSize;
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.HasPendingControl());

  // Finishing the stalled 2 MiB chunk fills the data byte budget, yet DriveTx
  // still flushes the queued ACK batch immediately before yielding.
  receiver.ClearTxBlocked();
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_FALSE(receiver.HasPendingControl());
  EXPECT_EQ(metrics_b_.write.bytes.Value(), kChunkSize);

  Pump(sender, receiver, *pipe);
  EXPECT_EQ(status_ab, Status::kSuccess);
  EXPECT_EQ(status_ba, Status::kSuccess);
  EXPECT_EQ(dst_ab, src_ab);
  EXPECT_EQ(dst_ba, src_ba);
}

TEST_F(TcpChannelSessionTest, DriveRxControlFramesDoNotConsumeDataBudget) {
  constexpr size_t kNumAcks = 32;
  constexpr size_t kAckReqLen = 64;
  std::vector<Byte> src_ab(kNumAcks * kAckReqLen, 0x11);
  std::vector<Byte> dst_ab(src_ab.size(), 0);

  constexpr size_t kNumDataChunks = 2;
  std::vector<Byte> src_ba(kNumDataChunks * kChunkSize, 0x22);
  std::vector<Byte> dst_ba(src_ba.size(), 0);
  resolve_dst_a_ = absl::MakeSpan(dst_ba);

  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata& req_meta)
      -> absl::Span<Byte> {
    return absl::MakeSpan(dst_ab.data() + req_meta[0] * kAckReqLen, kAckReqLen);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, /*recv_cb=*/nullptr,
                        &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  pipe->max_write = 4 * kChunkSize;
  pipe->max_read = 4 * kChunkSize;
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  Status status_ab = Status::kInProgress;
  Status status_ba = Status::kInProgress;
  queue_a_.Enqueue(RegisterMultiRequestPost(tracker_a_, src_ab.data(),
                                            dst_ab.data(), kNumAcks, kAckReqLen,
                                            [&](Status s) { status_ab = s; }));
  queue_b_.Enqueue(RegisterAndMakePost(tracker_b, src_ba.data(), dst_ba.data(),
                                       src_ba.size(),
                                       [&](Status s) { status_ba = s; }));

  // Send all 32 small requests A -> B and receive them on B so B queues 32
  // ACKs.
  bool has_more = false;
  do {
    ASSERT_TRUE(sender.DriveTx(has_more));
  } while (has_more);
  do {
    ASSERT_TRUE(receiver.DriveRx(has_more));
  } while (has_more);
  ASSERT_TRUE(receiver.HasPendingControl());

  // Flush the 32 ACKs and both 2 MiB chunks B -> A into the pipe.
  do {
    ASSERT_TRUE(receiver.DriveTx(has_more));
  } while (has_more);

  // A single DriveRx turn on A drains all 32 ACKs and both 2 MiB chunks
  // without the ACKs exhausting the 32-step data budget.
  ASSERT_TRUE(sender.DriveRx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_EQ(status_ab, Status::kSuccess);
  EXPECT_TRUE(pipe->b_to_a.empty());
  EXPECT_EQ(dst_ba, src_ba);

  Pump(sender, receiver, *pipe);
  EXPECT_EQ(status_ba, Status::kSuccess);
  EXPECT_EQ(dst_ab, src_ab);
}

TEST_F(TcpChannelSessionTest, DriveRxYieldsAtControlBudget) {
  constexpr size_t kNumAcks = 140;
  constexpr size_t kReqLen = 64;
  std::vector<Byte> src(kNumAcks * kReqLen, 0x33);
  std::vector<Byte> dst(src.size(), 0);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);

  Status done_status = Status::kInProgress;
  Handle handle = kInvalidHandle;
  {
    auto post =
        RegisterMultiRequestPost(tracker_a_, src.data(), dst.data(), kNumAcks,
                                 kReqLen, [&](Status s) { done_status = s; });
    ASSERT_NE(post, nullptr);
    handle = post->handle();
  }

  // Inject 140 serialized 64-byte ACK headers directly into the inbound pipe.
  for (size_t i = 0; i < kNumAcks; ++i) {
    DataHeader ack = {};
    ack.opcode = Opcode::kData;
    ack.handle = handle;
    ack.len = 0;
    ack.reqid = ReqId(static_cast<ReqId::ValueType>(i + 1));
    ack.index = chunk_t(0);
    ack.byte_offset = 0;
    std::array<Byte, HeaderUtil::kSize> buf;
    HeaderUtil::Serialize(ack, buf);
    pipe->b_to_a.insert(pipe->b_to_a.end(), buf.begin(), buf.end());
  }

  // First DriveRx caps control frames at 128 and yields with 12 ACKs left.
  bool has_more = false;
  ASSERT_TRUE(sender.DriveRx(has_more));
  EXPECT_TRUE(has_more);
  EXPECT_EQ(done_status, Status::kInProgress);
  EXPECT_EQ(pipe->b_to_a.size(), (kNumAcks - 128) * HeaderUtil::kSize);

  // Second DriveRx finishes the remaining 12 ACKs and completes the post.
  ASSERT_TRUE(sender.DriveRx(has_more));
  EXPECT_FALSE(has_more);
  EXPECT_TRUE(pipe->b_to_a.empty());
  EXPECT_EQ(done_status, Status::kSuccess);
}

TEST_F(TcpChannelSessionTest,
       FlushControlSendsQueuedAcksAndCompletesRxImmediately) {
  std::vector<Byte> src(1024, 0x4E);
  std::vector<Byte> dst(src.size(), 0);
  Status recv_status = Status::kInProgress;
  RecvPostCallback recv_b = [&](Status s, const Metadata&,
                                absl::Span<const Metadata>) { recv_status = s; };
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, &recv_b, &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  Status send_status = Status::kInProgress;
  queue_a_.Enqueue(RegisterAndMakePost(tracker_a_, src.data(), dst.data(),
                                       src.size(),
                                       [&](Status s) { send_status = s; }));

  // No-op when nothing is queued.
  ASSERT_TRUE(receiver.FlushControl());
  EXPECT_EQ(pipe->b_to_a_writes, 0);

  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  EXPECT_TRUE(receiver.HasPendingControl());
  EXPECT_EQ(recv_status, Status::kInProgress);

  // FlushControl writes the ACK batch and completes the RX post without
  // DriveTx.
  ASSERT_TRUE(receiver.FlushControl());
  EXPECT_FALSE(receiver.HasPendingControl());
  EXPECT_EQ(pipe->b_to_a_writes, 1);
  EXPECT_EQ(pipe->b_to_a.size(), HeaderUtil::kSize);
  EXPECT_EQ(recv_status, Status::kSuccess);

  ASSERT_TRUE(sender.DriveRx(has_more));
  EXPECT_EQ(send_status, Status::kSuccess);
  EXPECT_EQ(dst, src);
}

TEST_F(TcpChannelSessionTest, FlushControlNoOpsWhileDataFrameIsMidWrite) {
  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b_, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  std::vector<Byte> src_ab(512, 0x11);
  std::vector<Byte> dst_ab(src_ab.size(), 0);
  resolve_dst_b_ = absl::MakeSpan(dst_ab);

  std::vector<Byte> src_ba(512, 0x22);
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

  // Stall receiver mid-way through its outgoing data frame, then clear the
  // blocked flag to model simultaneous EPOLLIN and EPOLLOUT readiness.
  bool has_more = false;
  pipe->max_write = 16;
  ASSERT_TRUE(receiver.DriveTx(has_more));
  ASSERT_TRUE(receiver.IsTxBlocked());
  EXPECT_EQ(pipe->b_to_a_writes, 1);
  receiver.ClearTxBlocked();

  // Deliver incoming data on receiver so an ACK is queued while the partial
  // data cursor is still active; FlushControl must not interleave the ACK.
  pipe->max_write = Pipe::kDefaultMaxIo;
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.HasPendingControl());

  ASSERT_TRUE(receiver.FlushControl());
  EXPECT_TRUE(receiver.HasPendingControl());
  EXPECT_EQ(pipe->b_to_a_writes, 1);

  // Subsequent DriveTx finishes the partial data frame and then flushes the ACK
  // without corrupting wire framing in either direction.
  Pump(sender, receiver, *pipe);
  EXPECT_EQ(status_ab, Status::kSuccess);
  EXPECT_EQ(status_ba, Status::kSuccess);
  EXPECT_EQ(dst_ab, src_ab);
  EXPECT_EQ(dst_ba, src_ba);
}

TEST_F(TcpChannelSessionTest,
       FlushControlPartialWriteBlocksTxAndResumesViaDriveTx) {
  constexpr size_t kNumChunks = 4;
  constexpr size_t kChunkLen = 64 * 1024;
  const size_t len = kNumChunks * kChunkLen;
  std::vector<Byte> src(len, 0x3A);
  std::vector<Byte> dst(len, 0);
  Status recv_status = Status::kInProgress;
  RecvPostCallback recv_b = [&](Status s, const Metadata&,
                                absl::Span<const Metadata>) { recv_status = s; };
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata& req_meta)
      -> absl::Span<Byte> {
    return absl::MakeSpan(dst.data() + req_meta[0] * kChunkLen, kChunkLen);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, &recv_b, &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  queue_a_.Enqueue(RegisterMultiRequestPost(tracker_a_, src.data(), dst.data(),
                                            kNumChunks, kChunkLen));

  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.HasPendingControl());

  // Partial FlushControl write pauses TX and leaves completion deferred.
  pipe->max_write = 100;
  ASSERT_TRUE(receiver.FlushControl());
  EXPECT_TRUE(receiver.IsTxBlocked());
  EXPECT_TRUE(receiver.HasPendingControl());
  EXPECT_EQ(pipe->b_to_a.size(), 100);
  EXPECT_EQ(pipe->b_to_a_writes, 1);
  EXPECT_EQ(recv_status, Status::kInProgress);

  // Calling FlushControl again while blocked is a no-op.
  ASSERT_TRUE(receiver.FlushControl());
  EXPECT_EQ(pipe->b_to_a_writes, 1);

  // Unblocking TX lets DriveTx finish the staged ACK batch and complete RX.
  pipe->max_write = Pipe::kDefaultMaxIo;
  receiver.ClearTxBlocked();
  ASSERT_TRUE(receiver.DriveTx(has_more));
  EXPECT_FALSE(receiver.HasPendingControl());
  EXPECT_EQ(pipe->b_to_a.size(), kNumChunks * HeaderUtil::kSize);
  EXPECT_EQ(recv_status, Status::kSuccess);
}

TEST_F(TcpChannelSessionTest, FlushControlWriteErrorReturnsFalse) {
  std::vector<Byte> src(256, 0x5F);
  std::vector<Byte> dst(src.size(), 0);
  Status recv_status = Status::kInProgress;
  RecvPostCallback recv_b = [&](Status s, const Metadata&,
                                absl::Span<const Metadata>) { recv_status = s; };
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst);
  };
  PostTracker tracker_b(peer_a_, metrics_b_, tracer_b_, &recv_b, &resolve_b);

  auto pipe = std::make_shared<Pipe>();
  TcpChannelSession sender(std::make_unique<FakeStreamChannel>(pipe, true),
                           peer_b_, queue_a_, tracker_a_, metrics_a_, tracer_a_,
                           /*worker_id=*/0);
  TcpChannelSession receiver(std::make_unique<FakeStreamChannel>(pipe, false),
                             peer_a_, queue_b_, tracker_b, metrics_b_,
                             tracer_b_, /*worker_id=*/1);

  queue_a_.Enqueue(
      RegisterAndMakePost(tracker_a_, src.data(), dst.data(), src.size()));

  bool has_more = false;
  ASSERT_TRUE(sender.DriveTx(has_more));
  ASSERT_TRUE(receiver.DriveRx(has_more));
  ASSERT_TRUE(receiver.HasPendingControl());

  pipe->fail_write = true;
  EXPECT_FALSE(receiver.FlushControl());
  EXPECT_EQ(recv_status, Status::kInProgress);
}
}  // namespace
}  // namespace peregrine::internal::testing
