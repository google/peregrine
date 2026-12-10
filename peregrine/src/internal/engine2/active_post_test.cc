#include "peregrine/src/internal/engine2/active_post.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include "gtest/gtest.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/trace/trace_context.h"

namespace peregrine::internal::engine2 {
namespace {

RequestInfo MakeReqInfo(const ReqId reqid, const Op op, const uint64_t len,
                        const uint32_t nchunks) {
  return RequestInfo{
      .reqid = reqid,
      .nchunks = nchunks,
      .raddr = addr_t(0),
      .total_len = len,
      .op = op,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  };
}

DataHeader MakeChunk(const Handle handle, const ReqId reqid,
                     const uint32_t index, const uint64_t offset,
                     const uint32_t len) {
  DataHeader h = {};
  h.opcode = Opcode::kData;
  h.handle = handle;
  h.reqid = reqid;
  h.index = chunk_t(index);
  h.byte_offset = offset;
  h.len = len;
  return h;
}

TEST(ActivePostTest, RxAcquireRollbackCompleteAndDeferCallback) {
  std::vector<Byte> buf1(kChunkSize + 64, 0);
  std::vector<Byte> buf2(32, 0);
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf1.size(), 2),
      MakeReqInfo(ReqId(2), Op::kWrite, buf2.size(), 1),
  };
  const std::vector<Byte*> bufs = {buf1.data(), buf2.data()};

  Status done_status = Status::kInProgress;
  int callbacks = 0;
  auto post = ActivePost::CreateRx(
      ActivePost::Info{.handle = Handle(1),
                       .peer = Endpoint::Create("10.0.0.1:8000"),
                       .op = Op::kWrite,
                       .is_initiator = false},
      infos, bufs);
  post->SetOnDone([&](Status s) {
    done_status = s;
    ++callbacks;
  });

  // Invalid reqid, index, offset, and length rejected.
  EXPECT_EQ(
      post->AcquireRx(MakeChunk(Handle(1), kInvalidReqId, 0, 0, 32)).state,
      ChunkState::kInvalid);
  EXPECT_EQ(post->AcquireRx(MakeChunk(Handle(1), ReqId(3), 0, 0, 32)).state,
            ChunkState::kInvalid);
  EXPECT_EQ(post->AcquireRx(MakeChunk(Handle(1), ReqId(2), 1, 0, 32)).state,
            ChunkState::kInvalid);
  EXPECT_EQ(post->AcquireRx(MakeChunk(Handle(1), ReqId(2), 0, 0, 16)).state,
            ChunkState::kInvalid);

  // Acquire, duplicate sees kBusy, abort restores kEmpty.
  const DataHeader r1c0 = MakeChunk(Handle(1), ReqId(1), 0, 0, kChunkSize);
  ActivePost::AcquireResult res = post->AcquireRx(r1c0);
  EXPECT_EQ(res.state, ChunkState::kEmpty);
  EXPECT_EQ(res.dst, buf1.data());
  EXPECT_EQ(post->AcquireRx(r1c0).state, ChunkState::kBusy);
  post->AbortRx(r1c0);
  res = post->AcquireRx(r1c0);
  EXPECT_EQ(res.state, ChunkState::kEmpty);
  EXPECT_FALSE(post->CompleteRx(r1c0));
  EXPECT_EQ(post->AcquireRx(r1c0).state, ChunkState::kDone);

  // Complete remaining chunks across requests.
  const DataHeader r2c0 = MakeChunk(Handle(1), ReqId(2), 0, 0, 32);
  res = post->AcquireRx(r2c0);
  EXPECT_EQ(res.state, ChunkState::kEmpty);
  EXPECT_EQ(res.dst, buf2.data());
  EXPECT_FALSE(post->CompleteRx(r2c0));

  const DataHeader r1c1 = MakeChunk(Handle(1), ReqId(1), 1, kChunkSize, 64);
  res = post->AcquireRx(r1c1);
  EXPECT_EQ(res.state, ChunkState::kEmpty);
  EXPECT_EQ(res.dst, buf1.data() + kChunkSize);
  EXPECT_TRUE(post->CompleteRx(r1c1));

  // Callback stays deferred while `post` is held, then fires on drop.
  EXPECT_EQ(callbacks, 0);
  EXPECT_FALSE(post->TryFail());
  post.reset();
  EXPECT_EQ(callbacks, 1);
  EXPECT_EQ(done_status, Status::kSuccess);
}

TEST(ActivePostTest, TxMultiWordBitsetDuplicatesAndTracing) {
  std::vector<Byte> small_buf(16, 0x11);
  std::vector<Byte> multi_buf(2 * kChunkSize + 16, 0x22);
  std::vector<RequestInfo> infos;
  std::vector<Byte*> bufs;
  infos.reserve(65);
  bufs.reserve(65);
  for (uint32_t i = 0; i < 64; ++i) {
    infos.push_back(MakeReqInfo(ReqId(i + 1), Op::kWrite, small_buf.size(), 1));
    bufs.push_back(small_buf.data());
  }
  infos.push_back(MakeReqInfo(ReqId(65), Op::kWrite, multi_buf.size(), 3));
  bufs.push_back(multi_buf.data());

  Status done_status = Status::kInProgress;
  auto post = ActivePost::CreateTx(
      ActivePost::Info{.handle = Handle(2),
                       .peer = Endpoint::Create("10.0.0.1:8000"),
                       .op = Op::kWrite,
                       .is_initiator = true,
                       .trace_ctx = TraceContext(/*is_traced=*/true)},
      infos, bufs, [&](Status s) { done_status = s; });
  ASSERT_NE(post, nullptr);

  // Invalid reqid / index ignored.
  EXPECT_FALSE(
      post->AckTx(MakeChunk(Handle(2), kInvalidReqId, 0, 0, 0)).post_done);
  EXPECT_FALSE(post->AckTx(MakeChunk(Handle(2), ReqId(66), 0, 0, 0)).post_done);
  EXPECT_FALSE(post->AckTx(MakeChunk(Handle(2), ReqId(1), 1, 0, 0)).post_done);

  for (uint32_t i = 1; i <= 64; ++i) {
    const ActivePost::AckResult res =
        post->AckTx(MakeChunk(Handle(2), ReqId(i), 0, 0, 0));
    EXPECT_TRUE(res.req_done);
    EXPECT_FALSE(res.post_done);
  }
  // Duplicate ACK on word boundary bit 63.
  const ActivePost::AckResult dup =
      post->AckTx(MakeChunk(Handle(2), ReqId(64), 0, 0, 0));
  EXPECT_FALSE(dup.req_done);
  EXPECT_FALSE(dup.post_done);

  // Word 1 chunks (bits 64..66) for request 65.
  EXPECT_FALSE(post->AckTx(MakeChunk(Handle(2), ReqId(65), 0, 0, 0)).req_done);
  EXPECT_FALSE(post->AckTx(MakeChunk(Handle(2), ReqId(65), 0, 0, 0)).req_done);
  EXPECT_FALSE(
      post->AckTx(MakeChunk(Handle(2), ReqId(65), 1, kChunkSize, 0)).req_done);
  const ActivePost::AckResult last =
      post->AckTx(MakeChunk(Handle(2), ReqId(65), 2, 2 * kChunkSize, 0));
  EXPECT_TRUE(last.req_done);
  EXPECT_TRUE(last.post_done);

  post.reset();
  EXPECT_EQ(done_status, Status::kSuccess);
}

TEST(ActivePostTest, FailOnceAndNonTerminalDropSilent) {
  std::vector<Byte> buf(64, 0);
  const std::vector<RequestInfo> infos = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};
  const std::vector<Byte*> bufs = {buf.data()};

  int silent_callbacks = 0;
  {
    auto non_terminal = ActivePost::CreateTx(
        ActivePost::Info{.handle = Handle(3), .op = Op::kWrite}, infos, bufs,
        [&](Status) { ++silent_callbacks; });
    ASSERT_NE(non_terminal, nullptr);
  }
  EXPECT_EQ(silent_callbacks, 0);

  Status status = Status::kInProgress;
  auto post = ActivePost::CreateTx(
      ActivePost::Info{.handle = Handle(4), .op = Op::kWrite}, infos, bufs,
      [&](Status s) { status = s; });
  ASSERT_NE(post, nullptr);
  EXPECT_TRUE(post->TryFail());
  EXPECT_FALSE(post->TryFail());
  EXPECT_FALSE(post->AckTx(MakeChunk(Handle(4), ReqId(1), 0, 0, 0)).post_done);
  EXPECT_EQ(status, Status::kInProgress);
  post.reset();
  EXPECT_EQ(status, Status::kFailure);
}

TEST(ActivePostTest, RejectsInvalidCreationAndRoleMismatches) {
  std::vector<Byte> buf(64, 0);
  const std::vector<RequestInfo> one_req = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};

  const std::vector<Byte*> one_buf = {buf.data()};

  // Empty requests, mismatched bufs count, null/wrapping buf, non-dense reqid,
  // zero length, and mismatched chunk count all return nullptr.
  EXPECT_EQ(ActivePost::CreateTx(ActivePost::Info{.handle = Handle(5)}, {}, {}),
            nullptr);
  EXPECT_EQ(ActivePost::CreateRx(ActivePost::Info{.handle = Handle(5)}, one_req,
                                 /*rx_bufs=*/{}),
            nullptr);
  EXPECT_EQ(ActivePost::CreateTx(ActivePost::Info{.handle = Handle(5)}, one_req,
                                 /*tx_bufs=*/{}),
            nullptr);
  EXPECT_EQ(ActivePost::CreateRx(ActivePost::Info{.handle = Handle(5)}, one_req,
                                 std::vector<Byte*>{nullptr}),
            nullptr);
  auto* const wrapping_buf =
      reinterpret_cast<Byte*>(std::numeric_limits<uintptr_t>::max() - 16);
  EXPECT_EQ(ActivePost::CreateRx(ActivePost::Info{.handle = Handle(5)}, one_req,
                                 std::vector<Byte*>{wrapping_buf}),
            nullptr);
  EXPECT_EQ(ActivePost::CreateTx(ActivePost::Info{.handle = Handle(5)}, one_req,
                                 std::vector<Byte*>{wrapping_buf}),
            nullptr);
  EXPECT_EQ(ActivePost::CreateTx(ActivePost::Info{.handle = Handle(5)},
                                 std::vector<RequestInfo>{MakeReqInfo(
                                     ReqId(2), Op::kWrite, buf.size(), 1)},
                                 one_buf),
            nullptr);
  EXPECT_EQ(ActivePost::CreateTx(ActivePost::Info{.handle = Handle(5)},
                                 std::vector<RequestInfo>{
                                     MakeReqInfo(ReqId(1), Op::kWrite, 0, 1)},
                                 one_buf),
            nullptr);
  EXPECT_EQ(ActivePost::CreateTx(ActivePost::Info{.handle = Handle(5)},
                                 std::vector<RequestInfo>{MakeReqInfo(
                                     ReqId(1), Op::kWrite, buf.size(), 2)},
                                 one_buf),
            nullptr);

  // Total chunk count overflow returns nullptr for both RX and TX.
  constexpr uint32_t kMaxChunks = std::numeric_limits<uint32_t>::max();
  const std::vector<RequestInfo> overflow_reqs = {
      MakeReqInfo(ReqId(1), Op::kWrite, uint64_t{kMaxChunks} * kChunkSize,
                  kMaxChunks),
      MakeReqInfo(ReqId(2), Op::kWrite, buf.size(), 1),
  };
  const std::vector<Byte*> two_bufs = {buf.data(), buf.data()};
  EXPECT_EQ(ActivePost::CreateRx(ActivePost::Info{.handle = Handle(6)},
                                 overflow_reqs, two_bufs),
            nullptr);
  EXPECT_EQ(ActivePost::CreateTx(ActivePost::Info{.handle = Handle(7)},
                                 overflow_reqs, two_bufs),
            nullptr);

  // Calling TX methods on an RX post and RX methods on a TX post are safe
  // no-ops.
  auto rx = ActivePost::CreateRx(ActivePost::Info{.handle = Handle(8)}, one_req,
                                 one_buf);
  ASSERT_NE(rx, nullptr);
  const DataHeader chunk = MakeChunk(Handle(8), ReqId(1), 0, 0, 64);
  const ActivePost::AckResult rx_ack = rx->AckTx(chunk);
  EXPECT_FALSE(rx_ack.req_done);
  EXPECT_FALSE(rx_ack.post_done);

  auto tx = ActivePost::CreateTx(ActivePost::Info{.handle = Handle(9)}, one_req,
                                 one_buf);
  ASSERT_NE(tx, nullptr);
  EXPECT_EQ(tx->AcquireRx(chunk).state, ChunkState::kInvalid);
  EXPECT_FALSE(tx->CompleteRx(chunk));
  tx->AbortRx(chunk);
}

TEST(ActivePostTest, SetPostInfoStoresWireBytes) {
  std::vector<Byte> buf(64, 0);
  const std::vector<RequestInfo> one_req = {
      MakeReqInfo(ReqId(1), Op::kWrite, buf.size(), 1)};
  const std::vector<Byte*> one_buf = {buf.data()};

  auto post = ActivePost::CreateTx(ActivePost::Info{.handle = Handle(10)},
                                   one_req, one_buf);
  ASSERT_NE(post, nullptr);
  EXPECT_TRUE(post->post_info().empty());

  const std::vector<Byte> expected = {0x01, 0x02, 0x03, 0x04};
  post->SetPostInfo(expected);
  EXPECT_EQ(post->post_info().size(), expected.size());
  EXPECT_EQ(
      std::vector<Byte>(post->post_info().begin(), post->post_info().end()),
      expected);
}

}  // namespace
}  // namespace peregrine::internal::engine2
