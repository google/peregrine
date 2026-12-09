#include "peregrine/src/internal/engine2/peer_state.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/worker.h"
#include "peregrine/src/internal/trace/trace_context.h"

namespace peregrine::internal::engine2 {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

PeerId TestPeer() { return Endpoint::Create("127.0.0.1:20000"); }

std::shared_ptr<QueuedPost> MakePost(Handle handle,
                                     std::vector<uint32_t> chunks_per_req,
                                     TraceContext trace_ctx = {}) {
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
        .op = Op::kWrite,
        .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
    });
    bufs.push_back(&kDummyBuf);
  }
  auto qp = std::make_shared<QueuedPost>();
  qp->state = ActivePost::CreateTx(ActivePost::Info{.handle = handle,
                                                    .op = Op::kWrite,
                                                    .is_initiator = true,
                                                    .trace_ctx = trace_ctx},
                                   infos, bufs);
  return qp;
}

bool EnqueuePost(PeerState& state, std::shared_ptr<QueuedPost> post) {
  bool triggered = false;
  state.Enqueue(
      std::move(post),
      [&](const PeerId&, Handle, const TraceContext&) { triggered = true; });
  return triggered;
}

std::vector<Handle> HandlesOf(
    const std::vector<std::shared_ptr<QueuedPost>>& posts) {
  std::vector<Handle> handles;
  handles.reserve(posts.size());
  for (const std::shared_ptr<QueuedPost>& qp : posts) {
    handles.push_back(qp->state->handle());
  }
  return handles;
}

TEST(PeerStateTest, EnqueueTriggersSetupOnceAndWakesAssignedWorkers) {
  PeerState state(TestPeer());
  Worker w1(/*id=*/0, /*rail_id=*/0);
  Worker w2(/*id=*/1, /*rail_id=*/0);

  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));

  // Already setting up: does not re-trigger setup.
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));

  // Active channels keep setup suppressed and wake assigned workers.
  state.OnChannelReady(&w2);
  state.OnChannelReady(&w1);
  state.OnChannelReady(&w2);

  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(3), {1})));
}

TEST(PeerStateTest, AllConnectsFailedDrainsQueueAndAllowsRetry) {
  PeerState state(TestPeer());
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));

  ASSERT_TRUE(state.OnConnectsStarted(2));

  EXPECT_THAT(HandlesOf(state.OnConnectFailed()), IsEmpty());
  EXPECT_THAT(HandlesOf(state.OnConnectFailed()),
              ElementsAre(Handle(1), Handle(2)));
  EXPECT_EQ(state.work_queue().TryPull(), std::nullopt);

  // Next enqueue triggers setup again.
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(3), {1})));
}

TEST(PeerStateTest, ReadyChannelPreventsFailureOnLookupOrConnectFailure) {
  PeerState state(TestPeer());
  Worker w(/*id=*/0, /*rail_id=*/0);
  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));

  // Inbound channel arrives during setup: aborting setup is a no-op.
  state.OnChannelReady(&w, /*is_outbound=*/false);
  EXPECT_THAT(HandlesOf(state.AbortSetup()), IsEmpty());
  EXPECT_TRUE(state.work_queue().TryPull().has_value());
}

TEST(PeerStateTest, InboundOpenAndCloseDuringLookupDoesNotPrematurelyDrain) {
  PeerState state(TestPeer());
  Worker w(/*id=*/0, /*rail_id=*/0);

  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));

  // Inbound channel opens and closes while setup is still in flight.
  state.OnChannelReady(&w, /*is_outbound=*/false);
  EXPECT_THAT(HandlesOf(state.OnChannelClosed(&w)), IsEmpty());
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));

  // Setup completes and proceeds with outbound connects.
  EXPECT_TRUE(state.OnConnectsStarted(2));
  EXPECT_THAT(HandlesOf(state.OnConnectFailed()), IsEmpty());
  EXPECT_THAT(HandlesOf(state.OnConnectFailed()),
              ElementsAre(Handle(1), Handle(2)));
}

TEST(PeerStateTest, InboundArrivalBeforeConnectsSkipsOutboundConnects) {
  PeerState state(TestPeer());
  Worker w(/*id=*/0, /*rail_id=*/0);

  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));
  state.OnChannelReady(&w, /*is_outbound=*/false);
  EXPECT_FALSE(state.OnConnectsStarted(2));

  // Closing the inbound channel now cleanly drains queued posts.
  EXPECT_THAT(HandlesOf(state.OnChannelClosed(&w)), ElementsAre(Handle(1)));
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(2), {1})));
}

TEST(PeerStateTest, SetupTraceDeliveredOnceAndClearedOnAbort) {
  PeerState state(TestPeer());
  Worker w1(/*id=*/0, /*rail_id=*/0);
  Worker w2(/*id=*/1, /*rail_id=*/0);

  // Aborted setup clears any saved setup trace and drains queued posts.
  ASSERT_TRUE(EnqueuePost(
      state, MakePost(Handle(1), {1}, TraceContext(/*is_traced=*/true))));
  EXPECT_THAT(HandlesOf(state.AbortSetup()), ElementsAre(Handle(1)));

  // Subsequent traced setup delivers its trace on the first ready channel only.
  ASSERT_TRUE(EnqueuePost(
      state, MakePost(Handle(2), {1}, TraceContext(/*is_traced=*/true))));
  ASSERT_TRUE(state.OnConnectsStarted(2));
  const std::optional<PeerState::SetupTrace> first =
      state.OnChannelReady(&w1, /*is_outbound=*/true);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->handle, Handle(2));
  EXPECT_TRUE(first->trace_ctx.is_traced);

  EXPECT_EQ(state.OnChannelReady(&w2, /*is_outbound=*/true), std::nullopt);
}

TEST(PeerStateTest, ChannelCloseTracksPerWorkerCountsAndDrainsOnDead) {
  PeerState state(TestPeer());
  Worker w1(/*id=*/0, /*rail_id=*/0);
  Worker w2(/*id=*/1, /*rail_id=*/0);

  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));
  ASSERT_TRUE(state.OnConnectsStarted(2));
  state.OnChannelReady(&w1, /*is_outbound=*/true);
  state.OnChannelReady(&w2, /*is_outbound=*/true);
  state.OnChannelReady(&w2, /*is_outbound=*/false);

  // Closing one of two channels on the second worker keeps channels active.
  EXPECT_THAT(HandlesOf(state.OnChannelClosed(&w2)), IsEmpty());
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));

  // Closing the second worker's last channel still leaves the first active.
  EXPECT_THAT(HandlesOf(state.OnChannelClosed(&w2)), IsEmpty());
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(3), {1})));

  // Closing the last active channel with no pending connects or setups drains
  // all queued handles.
  EXPECT_THAT(HandlesOf(state.OnChannelClosed(&w1)),
              ElementsAre(Handle(1), Handle(2), Handle(3)));
  EXPECT_EQ(state.work_queue().TryPull(), std::nullopt);

  // Next enqueue triggers a fresh setup.
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(4), {1})));
}

TEST(PeerStateTest, ChannelCloseWaitsForPendingConnectsBeforeDraining) {
  PeerState state(TestPeer());
  Worker w1(/*id=*/0, /*rail_id=*/0);

  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));
  ASSERT_TRUE(state.OnConnectsStarted(2));
  state.OnChannelReady(&w1, /*is_outbound=*/true);

  EXPECT_THAT(HandlesOf(state.OnChannelClosed(&w1)), IsEmpty());
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));

  EXPECT_THAT(HandlesOf(state.OnConnectFailed()),
              ElementsAre(Handle(1), Handle(2)));
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(3), {1})));
}

}  // namespace
}  // namespace peregrine::internal::engine2
