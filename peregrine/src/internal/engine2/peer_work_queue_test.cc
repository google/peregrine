#include "peregrine/src/internal/engine2/peer_work_queue.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/post_tracker.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"

namespace peregrine::internal::engine2 {
namespace {

std::shared_ptr<QueuedPost> MakePost(Handle handle,
                                     std::vector<uint32_t> chunks_per_req,
                                     bool is_rx = false) {
  static Byte kDummyBuf = 0;
  std::vector<RequestInfo> infos;
  std::vector<Byte*> bufs;
  infos.reserve(chunks_per_req.size());
  bufs.reserve(chunks_per_req.size());
  for (size_t i = 0; i < chunks_per_req.size(); ++i) {
    infos.push_back(RequestInfo{
        .reqid = ReqId(static_cast<ReqId::ValueType>(i + 1)),
        .nchunks = chunks_per_req[i],
        .total_len = static_cast<uint64_t>(chunks_per_req[i]) * kChunkSize,
        .op = is_rx ? Op::kRead : Op::kWrite,
        .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
    });
    bufs.push_back(&kDummyBuf);
  }
  const ActivePost::Info info{
      .handle = handle,
      .op = is_rx ? Op::kRead : Op::kWrite,
      .is_initiator = true,
  };
  auto qp = std::make_shared<QueuedPost>();
  qp->state = is_rx ? ActivePost::CreateRx(info, infos, bufs)
                    : ActivePost::CreateTx(info, infos, bufs);
  if (is_rx) qp->post_info.push_back(0x01);
  return qp;
}

TEST(PeerWorkQueueTest, TryPullSlicesPostsInOrder) {
  PeerWorkQueue queue;
  queue.Enqueue(MakePost(Handle(1), {2, 1}));
  queue.Enqueue(MakePost(Handle(2), {1}));

  auto c0 = queue.TryPull();
  ASSERT_TRUE(c0.has_value());
  EXPECT_EQ(c0->post->state->handle(), Handle(1));
  EXPECT_EQ(c0->request_index, 0);
  EXPECT_EQ(c0->chunk_index, 0);

  auto c1 = queue.TryPull();
  ASSERT_TRUE(c1.has_value());
  EXPECT_EQ(c1->post->state->handle(), Handle(1));
  EXPECT_EQ(c1->request_index, 0);
  EXPECT_EQ(c1->chunk_index, 1);

  auto c2 = queue.TryPull();
  ASSERT_TRUE(c2.has_value());
  EXPECT_EQ(c2->post->state->handle(), Handle(1));
  EXPECT_EQ(c2->request_index, 1);
  EXPECT_EQ(c2->chunk_index, 0);

  auto c3 = queue.TryPull();
  ASSERT_TRUE(c3.has_value());
  EXPECT_EQ(c3->post->state->handle(), Handle(2));
  EXPECT_EQ(c3->request_index, 0);
  EXPECT_EQ(c3->chunk_index, 0);

  EXPECT_EQ(queue.TryPull(), std::nullopt);
}

TEST(PeerWorkQueueTest, PurgeDropsMatchingHandle) {
  PeerWorkQueue queue;
  queue.Enqueue(MakePost(Handle(1), {1}));
  queue.Enqueue(MakePost(Handle(2), {1}));
  queue.Purge(Handle(1));

  auto c = queue.TryPull();
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ(c->post->state->handle(), Handle(2));
  EXPECT_EQ(queue.TryPull(), std::nullopt);
}

TEST(PeerWorkQueueTest, DrainClearsQueue) {
  PeerWorkQueue queue;
  queue.Enqueue(MakePost(Handle(1), {1}));
  queue.Enqueue(MakePost(Handle(2), {1}));

  const std::vector<std::shared_ptr<QueuedPost>> drained = queue.Drain();
  ASSERT_EQ(drained.size(), 2);
  EXPECT_EQ(drained[0]->state->handle(), Handle(1));
  EXPECT_EQ(drained[1]->state->handle(), Handle(2));
  EXPECT_EQ(queue.TryPull(), std::nullopt);
}

TEST(PeerWorkQueueTest, PurgeRespectsRoleWhenStateAttached) {
  EngineMetrics metrics;
  TraceRecorder tracer(TraceConfig{.sample_every_n = 0});
  std::vector<Byte> buf(64, 0x11);
  PostTracker tracker(
      metrics, tracer, /*recv_cb=*/nullptr,
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(buf);
      });

  const PeerId peer = Endpoint::Create("127.0.0.1:20001");
  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf.data(), .len = buf.size()}};
  const std::vector<RequestInfo> write_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .total_len = buf.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  const Handle h(1);
  auto init_state = tracker.AddInitiator(h, peer, reqs, write_infos, nullptr, 0,
                                         TraceContext{});
  ASSERT_TRUE(init_state.ok());

  const std::vector<RequestInfo> read_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .total_len = buf.size(),
      .op = Op::kRead,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  auto resp_state = tracker.AddResponder(peer, h, read_infos, {}, 0);
  ASSERT_TRUE(resp_state.ok());

  PeerWorkQueue queue;
  auto init_qp = std::make_shared<QueuedPost>();
  init_qp->state = *init_state;
  auto resp_qp = std::make_shared<QueuedPost>();
  resp_qp->state = *resp_state;
  queue.Enqueue(std::move(init_qp));
  queue.Enqueue(std::move(resp_qp));

  // Purging the initiator post must leave the responder post with the same
  // handle intact.
  queue.Purge(h, /*is_initiator=*/true);
  auto c = queue.TryPull();
  ASSERT_TRUE(c.has_value());
  ASSERT_NE(c->post->state, nullptr);
  EXPECT_FALSE(c->post->state->is_initiator());
  EXPECT_EQ(queue.TryPull(), std::nullopt);
}

TEST(PeerWorkQueueTest, ControlOnlyPostYieldsSingleClaim) {
  PeerWorkQueue queue;
  queue.Enqueue(MakePost(Handle(7), {3, 2}, /*is_rx=*/true));

  auto c = queue.TryPull();
  ASSERT_TRUE(c.has_value());
  EXPECT_TRUE(c->post->state->is_rx());
  EXPECT_EQ(c->post->state->handle(), Handle(7));
  EXPECT_EQ(queue.TryPull(), std::nullopt);
}

}  // namespace
}  // namespace peregrine::internal::engine2
