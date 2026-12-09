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

using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;

PeerId TestPeer() { return Endpoint::Create("127.0.0.1:20000"); }

class PeerStateTest : public ::testing::Test {
 protected:
  PeerState MakePeerState() {
    return PeerState(
        TestPeer(),
        [this](const PeerId&, Handle, const TraceContext&) {
          ++setup_triggers_;
        },
        [this](const PeerId& peer) { return FailActivePosts(peer); });
  }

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
                                     infos, bufs, [this, handle](Status s) {
                                       if (s == Status::kFailure)
                                         failed_handles_.push_back(handle);
                                     });
    active_posts_.push_back(qp->state);
    return qp;
  }

  bool EnqueuePost(PeerState& state, std::shared_ptr<QueuedPost> post) {
    const int before = setup_triggers_;
    state.Enqueue(std::move(post));
    return setup_triggers_ > before;
  }

  std::vector<std::shared_ptr<ActivePost>> FailActivePosts(const PeerId& peer) {
    EXPECT_EQ(peer, TestPeer());
    std::vector<std::shared_ptr<ActivePost>> evicted =
        std::exchange(active_posts_, {});
    for (const std::shared_ptr<ActivePost>& post : evicted) {
      post->TryFail();
    }
    return evicted;
  }

  std::vector<Handle> TakeFailedHandles() {
    return std::exchange(failed_handles_, {});
  }

  int setup_triggers_ = 0;
  std::vector<std::shared_ptr<ActivePost>> active_posts_;
  std::vector<Handle> failed_handles_;
};

TEST_F(PeerStateTest, EnqueueTriggersSetupOnceAndWakesAssignedWorkers) {
  PeerState state = MakePeerState();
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

TEST_F(PeerStateTest, AllConnectsFailedDrainsQueueAndAllowsRetry) {
  PeerState state = MakePeerState();
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));

  ASSERT_TRUE(state.OnConnectsStarted(2));

  state.OnConnectFailed();
  EXPECT_THAT(TakeFailedHandles(), IsEmpty());
  state.OnConnectFailed();
  EXPECT_THAT(TakeFailedHandles(), UnorderedElementsAre(Handle(1), Handle(2)));
  EXPECT_EQ(state.work_queue().TryPull(), std::nullopt);

  // Next enqueue triggers setup again.
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(3), {1})));
}

TEST_F(PeerStateTest, ReadyChannelPreventsFailureOnLookupOrConnectFailure) {
  PeerState state = MakePeerState();
  Worker w(/*id=*/0, /*rail_id=*/0);
  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));

  // Inbound channel arrives during setup: aborting setup is a no-op.
  state.OnChannelReady(&w, /*is_outbound=*/false);
  state.AbortSetup();
  EXPECT_THAT(TakeFailedHandles(), IsEmpty());
  EXPECT_TRUE(state.work_queue().TryPull().has_value());
}

TEST_F(PeerStateTest, InboundOpenAndCloseDuringLookupDoesNotPrematurelyDrain) {
  PeerState state = MakePeerState();
  Worker w(/*id=*/0, /*rail_id=*/0);

  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));

  // Inbound channel opens and closes while setup is still in flight.
  state.OnChannelReady(&w, /*is_outbound=*/false);
  state.OnChannelClosed(&w);
  EXPECT_THAT(TakeFailedHandles(), IsEmpty());
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));

  // Setup completes and proceeds with outbound connects.
  EXPECT_TRUE(state.OnConnectsStarted(2));
  state.OnConnectFailed();
  EXPECT_THAT(TakeFailedHandles(), IsEmpty());
  state.OnConnectFailed();
  EXPECT_THAT(TakeFailedHandles(), UnorderedElementsAre(Handle(1), Handle(2)));
}

TEST_F(PeerStateTest, InboundArrivalBeforeConnectsSkipsOutboundConnects) {
  PeerState state = MakePeerState();
  Worker w(/*id=*/0, /*rail_id=*/0);

  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));
  state.OnChannelReady(&w, /*is_outbound=*/false);
  EXPECT_FALSE(state.OnConnectsStarted(2));

  // Closing the inbound channel now cleanly fails queued posts.
  state.OnChannelClosed(&w);
  EXPECT_THAT(TakeFailedHandles(), UnorderedElementsAre(Handle(1)));
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(2), {1})));
}

TEST_F(PeerStateTest, SetupTraceDeliveredOnceAndClearedOnAbort) {
  PeerState state = MakePeerState();
  Worker w1(/*id=*/0, /*rail_id=*/0);
  Worker w2(/*id=*/1, /*rail_id=*/0);

  // Aborted setup clears any saved setup trace and fails queued posts.
  ASSERT_TRUE(EnqueuePost(
      state, MakePost(Handle(1), {1}, TraceContext(/*is_traced=*/true))));
  state.AbortSetup();
  EXPECT_THAT(TakeFailedHandles(), UnorderedElementsAre(Handle(1)));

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

TEST_F(PeerStateTest, ChannelCloseTracksPerWorkerCountsAndDrainsOnDead) {
  PeerState state = MakePeerState();
  Worker w1(/*id=*/0, /*rail_id=*/0);
  Worker w2(/*id=*/1, /*rail_id=*/0);

  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));
  ASSERT_TRUE(state.OnConnectsStarted(2));
  state.OnChannelReady(&w1, /*is_outbound=*/true);
  state.OnChannelReady(&w2, /*is_outbound=*/true);
  state.OnChannelReady(&w2, /*is_outbound=*/false);

  // Closing one of two channels on the second worker keeps channels active.
  state.OnChannelClosed(&w2);
  EXPECT_THAT(TakeFailedHandles(), IsEmpty());
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));

  // Closing the second worker's last channel still leaves the first active.
  state.OnChannelClosed(&w2);
  EXPECT_THAT(TakeFailedHandles(), IsEmpty());
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(3), {1})));

  // Closing the last active channel with no pending connects or setups fails
  // all active and queued handles.
  state.OnChannelClosed(&w1);
  EXPECT_THAT(TakeFailedHandles(),
              UnorderedElementsAre(Handle(1), Handle(2), Handle(3)));
  EXPECT_EQ(state.work_queue().TryPull(), std::nullopt);

  // Next enqueue triggers a fresh setup.
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(4), {1})));
}

TEST_F(PeerStateTest, ChannelCloseWaitsForPendingConnectsBeforeDraining) {
  PeerState state = MakePeerState();
  Worker w1(/*id=*/0, /*rail_id=*/0);

  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));
  ASSERT_TRUE(state.OnConnectsStarted(2));
  state.OnChannelReady(&w1, /*is_outbound=*/true);

  state.OnChannelClosed(&w1);
  EXPECT_THAT(TakeFailedHandles(), IsEmpty());
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));

  state.OnConnectFailed();
  EXPECT_THAT(TakeFailedHandles(), UnorderedElementsAre(Handle(1), Handle(2)));
  EXPECT_TRUE(EnqueuePost(state, MakePost(Handle(3), {1})));
}

TEST_F(PeerStateTest, ChannelCloseFailsAlreadySentUnackedPostsAndQueuedPosts) {
  PeerState state = MakePeerState();
  Worker w1(/*id=*/0, /*rail_id=*/0);

  ASSERT_TRUE(EnqueuePost(state, MakePost(Handle(1), {1})));
  EXPECT_FALSE(EnqueuePost(state, MakePost(Handle(2), {1})));
  ASSERT_TRUE(state.OnConnectsStarted(1));
  state.OnChannelReady(&w1, /*is_outbound=*/true);

  // Pull post 1 from the queue and drop the claim, simulating a chunk fully
  // written to the socket while still awaiting its wire ACK.
  {
    std::optional<ChunkClaim> claim = state.work_queue().TryPull();
    ASSERT_TRUE(claim.has_value());
    EXPECT_EQ(claim->post->state->handle(), Handle(1));
  }
  EXPECT_THAT(TakeFailedHandles(), IsEmpty());

  // Closing the last channel must fail BOTH the already-sent unacked post and
  // the still-queued post.
  state.OnChannelClosed(&w1);
  EXPECT_THAT(TakeFailedHandles(), UnorderedElementsAre(Handle(1), Handle(2)));
  EXPECT_EQ(state.work_queue().TryPull(), std::nullopt);
}

TEST_F(PeerStateTest, EnqueueDropsAlreadyFailedPostWithoutTriggeringSetup) {
  PeerState state = MakePeerState();
  std::shared_ptr<QueuedPost> post = MakePost(Handle(1), {1});

  // Simulate a concurrent peer disconnect failing the post between
  // registration and enqueue.
  FailActivePosts(TestPeer());
  EXPECT_THAT(TakeFailedHandles(), IsEmpty());  // Still pinned by `post`.

  EXPECT_FALSE(EnqueuePost(state, std::move(post)));
  EXPECT_THAT(TakeFailedHandles(), UnorderedElementsAre(Handle(1)));
  EXPECT_EQ(state.work_queue().TryPull(), std::nullopt);
}

}  // namespace
}  // namespace peregrine::internal::engine2
