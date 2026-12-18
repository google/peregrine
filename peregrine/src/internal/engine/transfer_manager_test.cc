#include "peregrine/src/internal/engine/transfer_manager.h"

#include <sys/socket.h>
#include <sys/types.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/config.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/nicinfo.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/chunk/header_flatbuf.h"
#include "peregrine/src/internal/engine/active_post.h"
#include "peregrine/src/internal/engine/channel_manager.h"
#include "peregrine/src/internal/engine/connection_planner.h"
#include "peregrine/src/internal/engine/peer_discovery.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_event.h"
#include "peregrine/src/internal/trace/trace_recorder.h"

namespace peregrine::internal::testing {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::NotNull;

constexpr absl::Duration kWaitTimeout = absl::Seconds(10);

class TransferManagerTest : public ::testing::Test {
 protected:
  TransferManagerTest() : tracer_(TraceConfig{.sample_every_n = 0}) {
    self_.control_plane_listener = Endpoint::Create("127.0.0.1:10000");
    self_.tcp_nics = {{.rail_id = 0, .if_name = "lo"}};
  }

  std::unique_ptr<TransferManager> CreateTransferManager(
      GetPeerHostInfoFn lookup) {
    return TransferManager::Create(Config{}, self_, metrics_, tracer_,
                                   std::move(lookup));
  }

  Handle SubmitWrite(TransferManager& tm, const PeerId& peer,
                     ActivePost::OnDone on_complete = nullptr,
                     TraceContext trace_ctx = {}) {
    std::vector<Request> reqs = {
        {.op = Op::kWrite, .laddr = buf_.data(), .len = buf_.size()}};
    std::vector<RequestInfo> req_infos = {RequestInfo{
        .reqid = ReqId(1),
        .nchunks = 1,
        .total_len = buf_.size(),
        .op = Op::kWrite,
        .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
    }};
    const Handle handle(next_handle_++);
    auto state = tm.AddInitiator(peer, handle, reqs, req_infos,
                                 std::move(on_complete),
                                 /*start_mono_us=*/0, trace_ctx);
    EXPECT_TRUE(state.ok());
    if (!state.ok()) return kInvalidHandle;
    tm.Submit(std::move(*state), Metadata{}, req_infos);
    return handle;
  }

  uint32_t next_handle_ = 1;
  HostInfo self_;
  EngineMetrics metrics_;
  EngineMetrics peer_metrics_;
  TraceRecorder tracer_;
  std::array<Byte, 64> buf_ = {};
};

TEST_F(TransferManagerTest, CreateRejectsInvalidArguments) {
  auto dummy = [](const PeerId&) -> absl::StatusOr<HostInfo> {
    return absl::UnavailableError("unused");
  };
  Config invalid_cfg;
  invalid_cfg.num_conns_per_peer = 0;
  EXPECT_EQ(
      TransferManager::Create(invalid_cfg, self_, metrics_, tracer_, dummy),
      nullptr);
  EXPECT_EQ(TransferManager::Create(Config{}, self_, metrics_, tracer_,
                                    /*get_peer_host_info_fn=*/nullptr),
            nullptr);
}

TEST_F(TransferManagerTest, SubmitGetsHostInfoOncePerPeer) {
  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  absl::Notification peer_accepted;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20000");
  auto peer_cm = ChannelManager::Create(Config{}, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
        if (!peer_accepted.HasBeenNotified()) peer_accepted.Notify();
      });

  absl::Mutex mu;
  std::vector<PeerId> lookups;
  auto tm = CreateTransferManager(
      [&](const PeerId& peer) -> absl::StatusOr<HostInfo> {
        absl::MutexLock lock(mu);
        lookups.push_back(peer);
        return peer_info;
      });
  ASSERT_THAT(tm, NotNull());

  SubmitWrite(*tm, peer_info.control_plane_listener);
  SubmitWrite(*tm, peer_info.control_plane_listener);
  ASSERT_TRUE(peer_accepted.WaitForNotificationWithTimeout(kWaitTimeout));
  SubmitWrite(*tm, peer_info.control_plane_listener);

  tm.reset();
  absl::MutexLock lock(mu);
  EXPECT_THAT(lookups, ElementsAre(peer_info.control_plane_listener));
}

TEST_F(TransferManagerTest, InboundChannelMarksPeerReadyWithoutLookup) {
  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  absl::Notification peer_connected;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20001");
  auto peer_cm = ChannelManager::Create(Config{}, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel>) {});

  absl::Mutex mu;
  std::vector<PeerId> lookups;
  auto tm = CreateTransferManager(
      [&](const PeerId& peer) -> absl::StatusOr<HostInfo> {
        absl::MutexLock lock(mu);
        lookups.push_back(peer);
        return absl::UnavailableError("should not be called");
      });
  ASSERT_THAT(tm, NotNull());

  // Remote peer connects to us; handshake marks `peer_info` ready locally.
  const std::vector<ConnectionSpec> specs =
      PlanConnections(Config{}, peer_info, self_);
  ASSERT_FALSE(specs.empty());
  peer_cm->Connect(specs[0], [&](absl::StatusOr<std::unique_ptr<Channel>> ch) {
    ASSERT_TRUE(ch.ok()) << ch.status();
    absl::MutexLock lock(peer_mu);
    peer_channels.push_back(std::move(*ch));
    if (!peer_connected.HasBeenNotified()) peer_connected.Notify();
  });
  ASSERT_TRUE(peer_connected.WaitForNotificationWithTimeout(kWaitTimeout));
  // Wait briefly for our local poll thread to finish `onChannelReady`.
  absl::SleepFor(absl::Milliseconds(20));

  SubmitWrite(*tm, peer_info.control_plane_listener);
  absl::SleepFor(absl::Milliseconds(20));

  tm.reset();
  absl::MutexLock lock(mu);
  EXPECT_THAT(lookups, IsEmpty());
}

TEST_F(TransferManagerTest, LookupFailureFailsQueuedPostsAndRetries) {
  absl::Mutex mu;
  int calls = 0;
  auto tm =
      CreateTransferManager([&](const PeerId&) -> absl::StatusOr<HostInfo> {
        absl::MutexLock lock(mu);
        ++calls;
        return absl::UnavailableError("lookup failed");
      });
  ASSERT_THAT(tm, NotNull());

  const PeerId peer = Endpoint::Create("127.0.0.1:20002");
  absl::Notification failed1;
  Status status1 = Status::kInProgress;
  SubmitWrite(*tm, peer, [&](Status s) {
    status1 = s;
    failed1.Notify();
  });
  ASSERT_TRUE(failed1.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_EQ(status1, Status::kFailure);

  // Next submit retries the lookup.
  absl::Notification failed2;
  SubmitWrite(*tm, peer, [&](Status) { failed2.Notify(); });
  ASSERT_TRUE(failed2.WaitForNotificationWithTimeout(kWaitTimeout));

  absl::MutexLock lock(mu);
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(metrics_.write.errors.Value(), 2);
}

TEST_F(TransferManagerTest, ConnectFailureFailsQueuedPostsAndRetries) {
  const PeerId peer = Endpoint::Create("127.0.0.1:20003");
  HostInfo empty_peer;  // no listeners -> connect fails
  empty_peer.control_plane_listener = peer;

  absl::Mutex mu;
  int calls = 0;
  auto tm =
      CreateTransferManager([&](const PeerId&) -> absl::StatusOr<HostInfo> {
        absl::MutexLock lock(mu);
        ++calls;
        return empty_peer;
      });
  ASSERT_THAT(tm, NotNull());

  absl::Notification failed1;
  Status status1 = Status::kInProgress;
  SubmitWrite(*tm, peer, [&](Status s) {
    status1 = s;
    failed1.Notify();
  });
  ASSERT_TRUE(failed1.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_EQ(status1, Status::kFailure);

  absl::Notification failed2;
  SubmitWrite(*tm, peer, [&](Status) { failed2.Notify(); });
  ASSERT_TRUE(failed2.WaitForNotificationWithTimeout(kWaitTimeout));

  absl::MutexLock lock(mu);
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(metrics_.write.errors.Value(), 2);
}

TEST_F(TransferManagerTest, DestroyDuringBlockedLookupIsSafe) {
  absl::Notification in_lookup;
  absl::Notification release_lookup;
  auto tm =
      CreateTransferManager([&](const PeerId&) -> absl::StatusOr<HostInfo> {
        in_lookup.Notify();
        release_lookup.WaitForNotification();
        return absl::UnavailableError("cancelled");
      });
  ASSERT_THAT(tm, NotNull());

  SubmitWrite(*tm, Endpoint::Create("127.0.0.1:20004"));
  ASSERT_TRUE(in_lookup.WaitForNotificationWithTimeout(kWaitTimeout));

  // Unblock the lookup right before destroying; destructor joins setup thread.
  release_lookup.Notify();
  tm.reset();
}

TEST_F(TransferManagerTest, SubmitConnectsUsingActiveListenerRails) {
  Config cfg;
  cfg.allowed_devices = {"lo"};

  HostInfo local_info;
  local_info.control_plane_listener = Endpoint::Create("127.0.0.1:10010");
  local_info.tcp_nics = {
      {.rail_id = 0, .if_name = "filtered_out0"},
      {.rail_id = 1, .if_name = "lo"},
  };

  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20010");
  peer_info.tcp_nics = {
      {.rail_id = 0, .if_name = "filtered_out0"},
      {.rail_id = 1, .if_name = "lo"},
  };
  absl::Notification peer_accepted;
  int32_t accepted_local_rail = 0;
  int32_t accepted_remote_rail = 0;
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start([&](const PeerId&, int32_t local_rail, int32_t remote_rail,
                     std::unique_ptr<Channel>) {
    accepted_local_rail = local_rail;
    accepted_remote_rail = remote_rail;
    if (!peer_accepted.HasBeenNotified()) peer_accepted.Notify();
  });

  auto tm = TransferManager::Create(
      cfg, local_info, metrics_, tracer_,
      [&](const PeerId&) -> absl::StatusOr<HostInfo> { return peer_info; });
  ASSERT_THAT(tm, NotNull());

  SubmitWrite(*tm, peer_info.control_plane_listener);
  ASSERT_TRUE(peer_accepted.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_EQ(accepted_local_rail, 1);
  EXPECT_EQ(accepted_remote_rail, 1);
}

TEST_F(TransferManagerTest, ColdStartTracedSubmitRecordsConnSetupStages) {
  Config cfg;
  cfg.num_conns_per_peer = 2;
  cfg.allowed_devices = {"lo"};

  absl::Mutex accepted_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  int accepted_count = 0;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20011");
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(accepted_mu);
        peer_channels.push_back(std::move(ch));
        ++accepted_count;
      });

  auto tm = TransferManager::Create(
      cfg, self_, metrics_, tracer_,
      [&](const PeerId&) -> absl::StatusOr<HostInfo> { return peer_info; });
  ASSERT_THAT(tm, NotNull());

  const Handle traced_handle =
      SubmitWrite(*tm, peer_info.control_plane_listener,
                  /*on_complete=*/nullptr, TraceContext(/*is_traced=*/true));

  // Wait for both connections to be accepted and for kConnSetupDone locally.
  const absl::Time deadline = absl::Now() + kWaitTimeout;
  std::vector<TraceStage> setup_stages;
  while (absl::Now() < deadline) {
    setup_stages.clear();
    for (const TraceEvent& ev : tracer_.Buffer().Snapshot()) {
      if (ev.handle == traced_handle.value() &&
          (ev.stage == TraceStage::kConnSetupStart ||
           ev.stage == TraceStage::kGetPeerHostInfoDone ||
           ev.stage == TraceStage::kConnSetupDone)) {
        setup_stages.push_back(ev.stage);
      }
    }
    int count = 0;
    {
      absl::MutexLock lock(accepted_mu);
      count = accepted_count;
    }
    if (count == 2 && setup_stages.size() >= 3) break;
    absl::SleepFor(absl::Milliseconds(5));
  }
  EXPECT_THAT(setup_stages, ElementsAre(TraceStage::kConnSetupStart,
                                        TraceStage::kGetPeerHostInfoDone,
                                        TraceStage::kConnSetupDone));
}

TEST_F(TransferManagerTest, TcpConnectFailureRecordsConnectAndWriteErrors) {
  Config cfg;
  cfg.allowed_devices = {"lo"};

  // Obtain a loopback listener address and immediately close it so outbound
  // connects are refused.
  HostInfo closed_peer;
  closed_peer.control_plane_listener = Endpoint::Create("127.0.0.1:20012");
  {
    auto temp_cm = ChannelManager::Create(cfg, closed_peer, peer_metrics_);
    ASSERT_THAT(temp_cm, NotNull());
  }
  ASSERT_FALSE(closed_peer.data_plane_listeners.empty());

  auto tm = TransferManager::Create(
      cfg, self_, metrics_, tracer_,
      [&](const PeerId&) -> absl::StatusOr<HostInfo> { return closed_peer; });
  ASSERT_THAT(tm, NotNull());

  absl::Notification failed;
  Status status = Status::kInProgress;
  SubmitWrite(*tm, closed_peer.control_plane_listener, [&](Status s) {
    status = s;
    failed.Notify();
  });
  ASSERT_TRUE(failed.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_EQ(status, Status::kFailure);
  EXPECT_EQ(metrics_.tcp_connect_failures.Value(), 1);
  EXPECT_EQ(metrics_.write.errors.Value(), 1);
}

TEST_F(TransferManagerTest, ReconnectsAfterAllChannelsClose) {
  Config cfg;
  cfg.num_conns_per_peer = 1;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  int accepted_count = 0;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20013");
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
        ++accepted_count;
      });

  absl::Mutex lookup_mu;
  int lookup_count = 0;
  auto tm =
      TransferManager::Create(cfg, self_, metrics_, tracer_,
                              [&](const PeerId&) -> absl::StatusOr<HostInfo> {
                                absl::MutexLock lock(lookup_mu);
                                ++lookup_count;
                                return peer_info;
                              });
  ASSERT_THAT(tm, NotNull());

  // First submit establishes the initial channel.
  SubmitWrite(*tm, peer_info.control_plane_listener);
  {
    absl::MutexLock lock(peer_mu);
    const auto has_first = [&]() {
      peer_mu.AssertHeld();
      return accepted_count >= 1;
    };
    ASSERT_TRUE(
        peer_mu.AwaitWithTimeout(absl::Condition(&has_first), kWaitTimeout));
    // Close the peer's channel to trigger channel-close notification locally.
    peer_channels.clear();
  }

  // Once the local worker observes the closed channel and resets peer state to
  // idle, a subsequent submit re-runs peer setup and opens a fresh channel.
  const absl::Time deadline = absl::Now() + kWaitTimeout;
  bool reconnected = false;
  while (!reconnected && absl::Now() < deadline) {
    SubmitWrite(*tm, peer_info.control_plane_listener);
    absl::MutexLock lock(peer_mu);
    const auto has_second = [&]() {
      peer_mu.AssertHeld();
      return accepted_count >= 2;
    };
    reconnected = peer_mu.AwaitWithTimeout(absl::Condition(&has_second),
                                           absl::Milliseconds(50));
  }
  ASSERT_TRUE(reconnected);

  tm.reset();
  absl::MutexLock lock(lookup_mu);
  EXPECT_EQ(lookup_count, 2);
}

TEST_F(TransferManagerTest,
       InboundOpenAndCloseDuringBlockedLookupFailsWorkAndIgnoresStaleLookup) {
  Config cfg;
  cfg.num_conns_per_peer = 1;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  int peer_ready_count = 0;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20014");
  peer_info.tcp_nics = {{.rail_id = 0, .if_name = "lo"}};
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
        ++peer_ready_count;
      });

  absl::Notification in_lookup1;
  absl::Notification release_lookup1;
  absl::Mutex lookup_mu;
  int lookup_count = 0;
  absl::Notification write1_failed;
  Status write1_status = Status::kInProgress;
  auto tm =
      TransferManager::Create(cfg, self_, metrics_, tracer_,
                              [&](const PeerId&) -> absl::StatusOr<HostInfo> {
                                int call = 0;
                                {
                                  absl::MutexLock lock(lookup_mu);
                                  call = ++lookup_count;
                                }
                                if (call == 1) {
                                  in_lookup1.Notify();
                                  release_lookup1.WaitForNotification();
                                }
                                return peer_info;
                              });
  ASSERT_THAT(tm, NotNull());

  SubmitWrite(*tm, peer_info.control_plane_listener, [&](Status s) {
    write1_status = s;
    write1_failed.Notify();
  });
  ASSERT_TRUE(in_lookup1.WaitForNotificationWithTimeout(kWaitTimeout));

  // Remote peer opens an inbound channel and immediately closes it while the
  // lookup is blocked. Fate-sharing fails the in-flight/queued write and
  // advances the peer's epoch so the stale lookup result is ignored.
  const std::vector<ConnectionSpec> specs =
      PlanConnections(cfg, peer_info, self_);
  ASSERT_FALSE(specs.empty());
  peer_cm->Connect(specs[0], [&](absl::StatusOr<std::unique_ptr<Channel>> ch) {
    ASSERT_TRUE(ch.ok()) << ch.status();
    absl::MutexLock lock(peer_mu);
    peer_channels.push_back(std::move(*ch));
    ++peer_ready_count;
  });
  {
    absl::MutexLock lock(peer_mu);
    const auto has_inbound = [&]() {
      peer_mu.AssertHeld();
      return peer_ready_count >= 1;
    };
    ASSERT_TRUE(
        peer_mu.AwaitWithTimeout(absl::Condition(&has_inbound), kWaitTimeout));
    peer_channels.clear();
  }
  ASSERT_TRUE(write1_failed.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_EQ(write1_status, Status::kFailure);
  EXPECT_EQ(metrics_.write.errors.Value(), 1);

  // Unblocking the stale lookup must not initiate outbound connects.
  release_lookup1.Notify();
  absl::SleepFor(absl::Milliseconds(30));
  {
    absl::MutexLock lock(peer_mu);
    EXPECT_EQ(peer_ready_count, 1);
  }

  // A subsequent submit runs a fresh lookup and establishes a new channel.
  SubmitWrite(*tm, peer_info.control_plane_listener);
  {
    absl::MutexLock lock(peer_mu);
    const auto has_outbound = [&]() {
      peer_mu.AssertHeld();
      return peer_ready_count >= 2;
    };
    ASSERT_TRUE(
        peer_mu.AwaitWithTimeout(absl::Condition(&has_outbound), kWaitTimeout));
  }

  tm.reset();
  absl::MutexLock lock(lookup_mu);
  EXPECT_EQ(lookup_count, 2);
}

TEST_F(TransferManagerTest, InboundArrivalDuringBlockedLookupSkipsOutbound) {
  Config cfg;
  cfg.num_conns_per_peer = 1;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  int inbound_accepted_on_peer = 0;
  absl::Notification outbound_from_peer_done;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20016");
  peer_info.tcp_nics = {{.rail_id = 0, .if_name = "lo"}};
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
        ++inbound_accepted_on_peer;
      });

  absl::Notification in_lookup;
  absl::Notification release_lookup;
  auto tm =
      TransferManager::Create(cfg, self_, metrics_, tracer_,
                              [&](const PeerId&) -> absl::StatusOr<HostInfo> {
                                in_lookup.Notify();
                                release_lookup.WaitForNotification();
                                return peer_info;
                              });
  ASSERT_THAT(tm, NotNull());

  SubmitWrite(*tm, peer_info.control_plane_listener);
  ASSERT_TRUE(in_lookup.WaitForNotificationWithTimeout(kWaitTimeout));

  // Remote peer establishes an inbound channel while the lookup is blocked.
  const std::vector<ConnectionSpec> specs =
      PlanConnections(cfg, peer_info, self_);
  ASSERT_FALSE(specs.empty());
  peer_cm->Connect(specs[0], [&](absl::StatusOr<std::unique_ptr<Channel>> ch) {
    ASSERT_TRUE(ch.ok()) << ch.status();
    absl::MutexLock lock(peer_mu);
    peer_channels.push_back(std::move(*ch));
    outbound_from_peer_done.Notify();
  });
  ASSERT_TRUE(
      outbound_from_peer_done.WaitForNotificationWithTimeout(kWaitTimeout));
  absl::SleepFor(absl::Milliseconds(20));

  // Once the lookup finishes, the peer is already ready so no outbound connect
  // is started.
  release_lookup.Notify();
  absl::SleepFor(absl::Milliseconds(30));

  tm.reset();
  absl::MutexLock lock(peer_mu);
  EXPECT_EQ(inbound_accepted_on_peer, 0);
}

TEST_F(TransferManagerTest,
       SingleChannelDisconnectClosesRemainingChannelsAndFailsPosts) {
  Config cfg;
  cfg.num_conns_per_peer = 4;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  int accepted_count = 0;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20017");
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
        ++accepted_count;
      });

  absl::Mutex lookup_mu;
  int lookup_count = 0;
  absl::Notification write_failed;
  Status write_status = Status::kInProgress;
  auto tm =
      TransferManager::Create(cfg, self_, metrics_, tracer_,
                              [&](const PeerId&) -> absl::StatusOr<HostInfo> {
                                absl::MutexLock lock(lookup_mu);
                                ++lookup_count;
                                return peer_info;
                              });
  ASSERT_THAT(tm, NotNull());

  SubmitWrite(*tm, peer_info.control_plane_listener, [&](Status s) {
    write_status = s;
    write_failed.Notify();
  });

  // Wait for all 4 channels to be accepted and drain the sent write bytes so
  // the post is in-flight and unacked before closing one channel.
  const size_t expected_bytes = HeaderUtil::PostInfoFrameSize(1).value() +
                                HeaderUtil::kSize + buf_.size();
  std::vector<std::unique_ptr<Channel>> kept_channels;
  {
    absl::MutexLock lock(peer_mu);
    const auto has_four = [&]() {
      peer_mu.AssertHeld();
      return accepted_count >= 4;
    };
    ASSERT_TRUE(
        peer_mu.AwaitWithTimeout(absl::Condition(&has_four), kWaitTimeout));

    size_t received = 0;
    const absl::Time deadline = absl::Now() + kWaitTimeout;
    while (received < expected_bytes && absl::Now() < deadline) {
      for (const std::unique_ptr<Channel>& ch : peer_channels) {
        if (received >= expected_bytes) break;
        const ssize_t n = ch->Discard(expected_bytes - received);
        if (n > 0) received += static_cast<size_t>(n);
      }
      if (received < expected_bytes) absl::SleepFor(absl::Milliseconds(5));
    }
    ASSERT_EQ(received, expected_bytes);
    EXPECT_FALSE(write_failed.HasBeenNotified());

    // Close only 1 of the 4 channels; keep the other 3 open to observe EOF.
    peer_channels.pop_back();
    kept_channels = std::move(peer_channels);
    peer_channels.clear();
  }

  // Fate-sharing must fail the unacked write AND close all 3 sibling channels.
  ASSERT_TRUE(write_failed.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_EQ(write_status, Status::kFailure);

  for (const std::unique_ptr<Channel>& ch : kept_channels) {
    bool eof = false;
    const absl::Time deadline = absl::Now() + kWaitTimeout;
    while (!eof && absl::Now() < deadline) {
      Byte b = 0;
      const ssize_t n = ::recv(ch->GetFd().value(), &b, 1, 0);
      if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
        eof = true;
      } else {
        absl::SleepFor(absl::Milliseconds(5));
      }
    }
    EXPECT_TRUE(eof);
  }
  kept_channels.clear();

  // A subsequent submit cleanly reconnects with a fresh set of 4 channels.
  SubmitWrite(*tm, peer_info.control_plane_listener);
  {
    absl::MutexLock lock(peer_mu);
    const auto has_reconnected = [&]() {
      peer_mu.AssertHeld();
      return accepted_count >= 8;
    };
    ASSERT_TRUE(peer_mu.AwaitWithTimeout(absl::Condition(&has_reconnected),
                                         kWaitTimeout));
  }

  tm.reset();
  absl::MutexLock lock(lookup_mu);
  EXPECT_EQ(lookup_count, 2);
}

TEST_F(TransferManagerTest, PartialConnectFailureKeepsPeerAlive) {
  Config cfg;
  cfg.num_conns_per_peer = 2;
  cfg.allowed_devices = {"lo"};

  // Leave local host unrailed so PlanConnections rotates across both remote
  // listeners (one live and one closed).
  HostInfo local_info;
  local_info.control_plane_listener = Endpoint::Create("127.0.0.1:10018");

  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20018");
  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
      });

  HostInfo closed_host;
  closed_host.control_plane_listener = peer_info.control_plane_listener;
  {
    auto temp_cm = ChannelManager::Create(cfg, closed_host, peer_metrics_);
    ASSERT_THAT(temp_cm, NotNull());
  }
  ASSERT_FALSE(closed_host.data_plane_listeners.empty());
  NicInfo dead_listener = closed_host.data_plane_listeners[0];
  dead_listener.name = "dead_nic";
  peer_info.data_plane_listeners.push_back(std::move(dead_listener));

  auto tm = TransferManager::Create(
      cfg, local_info, metrics_, tracer_,
      [&](const PeerId&) -> absl::StatusOr<HostInfo> { return peer_info; });
  ASSERT_THAT(tm, NotNull());

  SubmitWrite(*tm, peer_info.control_plane_listener);

  // Wait for the surviving channel to receive the write and the dead listener
  // connect to record its failure without failing the write.
  const size_t expected_bytes = HeaderUtil::PostInfoFrameSize(1).value() +
                                HeaderUtil::kSize + buf_.size();
  {
    absl::MutexLock lock(peer_mu);
    const auto has_channel = [&]() {
      peer_mu.AssertHeld();
      return !peer_channels.empty();
    };
    ASSERT_TRUE(
        peer_mu.AwaitWithTimeout(absl::Condition(&has_channel), kWaitTimeout));
    size_t received = 0;
    const absl::Time deadline = absl::Now() + kWaitTimeout;
    while (received < expected_bytes && absl::Now() < deadline) {
      const ssize_t n = peer_channels[0]->Discard(expected_bytes - received);
      if (n > 0) {
        received += static_cast<size_t>(n);
      } else {
        absl::SleepFor(absl::Milliseconds(5));
      }
    }
    ASSERT_EQ(received, expected_bytes);
  }
  const absl::Time deadline = absl::Now() + kWaitTimeout;
  while (metrics_.tcp_connect_failures.Value() < 1 && absl::Now() < deadline) {
    absl::SleepFor(absl::Milliseconds(5));
  }
  EXPECT_EQ(metrics_.tcp_connect_failures.Value(), 1);
  EXPECT_EQ(metrics_.write.errors.Value(), 0);
}

TEST_F(TransferManagerTest, FailsSentButUnackedPostWhenLastChannelCloses) {
  Config cfg;
  cfg.num_conns_per_peer = 1;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::unique_ptr<Channel> peer_channel;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:20015");
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channel = std::move(ch);
      });

  auto tm = TransferManager::Create(
      cfg, self_, metrics_, tracer_,
      [&](const PeerId&) -> absl::StatusOr<HostInfo> { return peer_info; });
  ASSERT_THAT(tm, NotNull());

  absl::Notification failed;
  Status status = Status::kInProgress;
  SubmitWrite(*tm, peer_info.control_plane_listener, [&](Status s) {
    status = s;
    failed.Notify();
  });

  // Wait until the peer accepts the channel and receives all bytes of the
  // sent write (PostInfo + DataHeader + payload) without sending an ACK.
  const size_t expected_bytes = HeaderUtil::PostInfoFrameSize(1).value() +
                                HeaderUtil::kSize + buf_.size();
  {
    absl::MutexLock lock(peer_mu);
    const auto has_channel = [&]() {
      peer_mu.AssertHeld();
      return peer_channel != nullptr;
    };
    ASSERT_TRUE(
        peer_mu.AwaitWithTimeout(absl::Condition(&has_channel), kWaitTimeout));
    size_t received = 0;
    const absl::Time deadline = absl::Now() + kWaitTimeout;
    while (received < expected_bytes && absl::Now() < deadline) {
      const ssize_t n = peer_channel->Discard(expected_bytes - received);
      if (n > 0) {
        received += static_cast<size_t>(n);
      } else {
        absl::SleepFor(absl::Milliseconds(5));
      }
    }
    ASSERT_EQ(received, expected_bytes);
    EXPECT_FALSE(failed.HasBeenNotified());
    // Close the peer's only channel without ACKing the already-sent write.
    peer_channel.reset();
  }

  ASSERT_TRUE(failed.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_EQ(status, Status::kFailure);
  EXPECT_EQ(metrics_.write.errors.Value(), 1);
}

TEST_F(TransferManagerTest, LoopbackWorkerCountIsCappedIndependentlyOfConns) {
  Config cfg;
  cfg.num_conns_per_peer = 16;
  cfg.allowed_devices = {"lo"};
  auto tm =
      TransferManager::Create(cfg, self_, metrics_, tracer_,
                              [](const PeerId&) -> absl::StatusOr<HostInfo> {
                                return absl::UnavailableError("unused");
                              });
  ASSERT_THAT(tm, NotNull());
  EXPECT_EQ(tm->NumWorkersForRail(0), 2);
  EXPECT_EQ(tm->NumWorkers(), 2);
}

struct InboundPeer {
  HostInfo info;
  std::unique_ptr<ChannelManager> cm;
  std::vector<std::unique_ptr<Channel>> channels;

  void Init(const Config& cfg, const char* addr, EngineMetrics& metrics) {
    info.control_plane_listener = Endpoint::Create(addr);
    info.tcp_nics = {{.rail_id = 0, .if_name = "lo"}};
    cm = ChannelManager::Create(cfg, info, metrics);
    ASSERT_THAT(cm, NotNull());
    cm->Start([](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel>) {});
  }

  void ConnectTo(const Config& cfg, const HostInfo& target) {
    const std::vector<ConnectionSpec> specs =
        PlanConnections(cfg, info, target);
    ASSERT_FALSE(specs.empty());
    absl::Notification done;
    std::unique_ptr<Channel> ch;
    cm->Connect(specs[0], [&](absl::StatusOr<std::unique_ptr<Channel>> res) {
      EXPECT_TRUE(res.ok()) << res.status();
      if (res.ok()) ch = std::move(*res);
      done.Notify();
    });
    ASSERT_TRUE(done.WaitForNotificationWithTimeout(kWaitTimeout));
    ASSERT_THAT(ch, NotNull());
    channels.push_back(std::move(ch));
  }
};

// Probes which local worker owns a connected peer channel by registering a
// traced 1-chunk write and sending its ACK directly over that channel.
int ProbeChannelWorker(TransferManager& tm, TraceRecorder& tracer,
                       uint32_t& next_handle, std::array<Byte, 64>& buf,
                       Channel& peer_ch, const PeerId& peer) {
  const Handle handle(next_handle++);
  std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf.data(), .len = buf.size()}};
  std::vector<RequestInfo> req_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .total_len = buf.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  absl::Notification done;
  {
    auto state = tm.AddInitiator(
        peer, handle, reqs, req_infos, [&](Status) { done.Notify(); },
        /*start_mono_us=*/0, TraceContext(/*is_traced=*/true));
    EXPECT_TRUE(state.ok());
  }

  DataHeader ack{};
  ack.opcode = Opcode::kData;
  ack.handle = handle;
  ack.len = 0;
  ack.reqid = ReqId(1);
  ack.index = chunk_t(0);
  std::array<Byte, HeaderUtil::kSize> wire = {};
  HeaderUtil::Serialize(ack, wire);
  EXPECT_EQ(::send(peer_ch.GetFd().value(), wire.data(), wire.size(), 0),
            static_cast<ssize_t>(wire.size()));
  EXPECT_TRUE(done.WaitForNotificationWithTimeout(kWaitTimeout));

  for (const TraceEvent& ev : tracer.Buffer().Snapshot()) {
    if (ev.handle == handle.value() && ev.stage == TraceStage::kRequestDone) {
      return ev.worker_id;
    }
  }
  return 0;
}

TEST_F(TransferManagerTest,
       InterleavedMultiPeerConnectionsSpreadAcrossWorkers) {
  Config cfg;
  cfg.allowed_devices = {"lo"};
  auto tm =
      TransferManager::Create(cfg, self_, metrics_, tracer_,
                              [](const PeerId&) -> absl::StatusOr<HostInfo> {
                                return absl::UnavailableError("unused");
                              });
  ASSERT_THAT(tm, NotNull());
  ASSERT_EQ(tm->NumWorkersForRail(0), 2);

  InboundPeer peer_a;
  InboundPeer peer_b;
  ASSERT_NO_FATAL_FAILURE(peer_a.Init(cfg, "127.0.0.1:20019", peer_metrics_));
  ASSERT_NO_FATAL_FAILURE(peer_b.Init(cfg, "127.0.0.1:20020", peer_metrics_));

  auto probe = [&](InboundPeer& p) {
    return ProbeChannelWorker(*tm, tracer_, next_handle_, buf_,
                              *p.channels.back(),
                              p.info.control_plane_listener);
  };

  // Interleave A1, B1, A2, B2: global round-robin would collide both peers onto
  // one worker; peer-spread places each peer across both workers.
  ASSERT_NO_FATAL_FAILURE(peer_a.ConnectTo(cfg, self_));
  const int w_a1 = probe(peer_a);
  ASSERT_GT(w_a1, 0);

  ASSERT_NO_FATAL_FAILURE(peer_b.ConnectTo(cfg, self_));
  const int w_b1 = probe(peer_b);
  ASSERT_GT(w_b1, 0);
  EXPECT_NE(w_a1, w_b1);

  ASSERT_NO_FATAL_FAILURE(peer_a.ConnectTo(cfg, self_));
  const int w_a2 = probe(peer_a);
  EXPECT_GT(w_a2, 0);
  EXPECT_NE(w_a1, w_a2);

  ASSERT_NO_FATAL_FAILURE(peer_b.ConnectTo(cfg, self_));
  const int w_b2 = probe(peer_b);
  EXPECT_GT(w_b2, 0);
  EXPECT_NE(w_b1, w_b2);

  // Multi-channel disconnect releases load cleanly so reconnect spreads again.
  absl::Notification peer_a_dead;
  SubmitWrite(*tm, peer_a.info.control_plane_listener,
              [&](Status) { peer_a_dead.Notify(); });
  peer_a.channels.clear();
  ASSERT_TRUE(peer_a_dead.WaitForNotificationWithTimeout(kWaitTimeout));

  ASSERT_NO_FATAL_FAILURE(peer_a.ConnectTo(cfg, self_));
  const int w_a3 = probe(peer_a);
  ASSERT_NO_FATAL_FAILURE(peer_a.ConnectTo(cfg, self_));
  const int w_a4 = probe(peer_a);
  EXPECT_GT(w_a3, 0);
  EXPECT_GT(w_a4, 0);
  EXPECT_NE(w_a3, w_a4);
}

TEST_F(TransferManagerTest, SingleChannelDisconnectReleasesWorkerLoad) {
  Config cfg;
  cfg.allowed_devices = {"lo"};
  auto tm =
      TransferManager::Create(cfg, self_, metrics_, tracer_,
                              [](const PeerId&) -> absl::StatusOr<HostInfo> {
                                return absl::UnavailableError("unused");
                              });
  ASSERT_THAT(tm, NotNull());
  ASSERT_EQ(tm->NumWorkersForRail(0), 2);

  InboundPeer peer_a;
  InboundPeer peer_b;
  InboundPeer peer_c;
  ASSERT_NO_FATAL_FAILURE(peer_a.Init(cfg, "127.0.0.1:20021", peer_metrics_));
  ASSERT_NO_FATAL_FAILURE(peer_b.Init(cfg, "127.0.0.1:20022", peer_metrics_));
  ASSERT_NO_FATAL_FAILURE(peer_c.Init(cfg, "127.0.0.1:20023", peer_metrics_));

  auto probe = [&](InboundPeer& p) {
    return ProbeChannelWorker(*tm, tracer_, next_handle_, buf_,
                              *p.channels.back(),
                              p.info.control_plane_listener);
  };

  // A takes worker 0, B takes worker 1.
  ASSERT_NO_FATAL_FAILURE(peer_a.ConnectTo(cfg, self_));
  const int w_a = probe(peer_a);
  ASSERT_GT(w_a, 0);

  ASSERT_NO_FATAL_FAILURE(peer_b.ConnectTo(cfg, self_));
  const int w_b = probe(peer_b);
  ASSERT_GT(w_b, 0);
  ASSERT_NE(w_a, w_b);

  // Dropping B's sole channel triggers peer teardown directly without
  // `onCloseChannels`; releasing B's load lets C take B's idle worker instead
  // of defaulting back to A's busy worker 0.
  absl::Notification peer_b_dead;
  SubmitWrite(*tm, peer_b.info.control_plane_listener,
              [&](Status) { peer_b_dead.Notify(); });
  peer_b.channels.clear();
  ASSERT_TRUE(peer_b_dead.WaitForNotificationWithTimeout(kWaitTimeout));

  ASSERT_NO_FATAL_FAILURE(peer_c.ConnectTo(cfg, self_));
  EXPECT_EQ(probe(peer_c), w_b);
}

TEST_F(TransferManagerTest, ConsecutiveSmallWritesRotateAcrossWorkers) {
  Config cfg;
  cfg.allowed_devices = {"lo"};
  auto tm =
      TransferManager::Create(cfg, self_, metrics_, tracer_,
                              [](const PeerId&) -> absl::StatusOr<HostInfo> {
                                return absl::UnavailableError("unused");
                              });
  ASSERT_THAT(tm, NotNull());
  ASSERT_EQ(tm->NumWorkersForRail(0), 2);

  InboundPeer peer;
  ASSERT_NO_FATAL_FAILURE(peer.Init(cfg, "127.0.0.1:20024", peer_metrics_));
  ASSERT_NO_FATAL_FAILURE(peer.ConnectTo(cfg, self_));
  const int w0 =
      ProbeChannelWorker(*tm, tracer_, next_handle_, buf_, *peer.channels[0],
                         peer.info.control_plane_listener);
  ASSERT_NO_FATAL_FAILURE(peer.ConnectTo(cfg, self_));
  const int w1 =
      ProbeChannelWorker(*tm, tracer_, next_handle_, buf_, *peer.channels[1],
                         peer.info.control_plane_listener);
  ASSERT_GT(w0, 0);
  ASSERT_GT(w1, 0);
  ASSERT_NE(w0, w1);

  const size_t expected_bytes = HeaderUtil::PostInfoFrameSize(1).value() +
                                HeaderUtil::kSize + buf_.size();
  constexpr int kNumWrites = 40;
  std::array<int, 2> sent_on = {0, 0};

  for (int i = 0; i < kNumWrites; ++i) {
    absl::Notification done;
    const Handle handle =
        SubmitWrite(*tm, peer.info.control_plane_listener, [&](Status s) {
          EXPECT_EQ(s, Status::kSuccess);
          done.Notify();
        });
    ASSERT_NE(handle, kInvalidHandle);

    int sender_ch = -1;
    size_t received = 0;
    const absl::Time deadline = absl::Now() + kWaitTimeout;
    while (received < expected_bytes && absl::Now() < deadline) {
      for (int c = 0; c < 2 && received < expected_bytes; ++c) {
        const ssize_t n = peer.channels[c]->Discard(expected_bytes - received);
        if (n > 0) {
          if (sender_ch < 0) sender_ch = c;
          received += static_cast<size_t>(n);
        }
      }
      if (received < expected_bytes) absl::SleepFor(absl::Milliseconds(1));
    }
    ASSERT_EQ(received, expected_bytes);
    ASSERT_GE(sender_ch, 0);
    ++sent_on[sender_ch];

    DataHeader ack{};
    ack.opcode = Opcode::kData;
    ack.handle = handle;
    ack.len = 0;
    ack.reqid = ReqId(1);
    ack.index = chunk_t(0);
    std::array<Byte, HeaderUtil::kSize> wire = {};
    HeaderUtil::Serialize(ack, wire);
    ASSERT_EQ(::send(peer.channels[sender_ch]->GetFd().value(), wire.data(),
                     wire.size(), 0),
              static_cast<ssize_t>(wire.size()));
    ASSERT_TRUE(done.WaitForNotificationWithTimeout(kWaitTimeout));
  }

  EXPECT_EQ(sent_on[0] + sent_on[1], kNumWrites);
  EXPECT_GE(sent_on[0], kNumWrites / 4);
  EXPECT_GE(sent_on[1], kNumWrites / 4);
}

TEST_F(TransferManagerTest, PerPeerTrackerIsolatesSameHandleAcrossPeers) {
  Config cfg;
  cfg.allowed_devices = {"lo"};
  auto tm =
      TransferManager::Create(cfg, self_, metrics_, tracer_,
                              [](const PeerId&) -> absl::StatusOr<HostInfo> {
                                return absl::UnavailableError("unused");
                              });
  ASSERT_THAT(tm, NotNull());

  const std::vector<Request> reqs = {
      {.op = Op::kWrite, .laddr = buf_.data(), .len = buf_.size()}};
  const std::vector<RequestInfo> req_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .total_len = buf_.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  EXPECT_EQ(tm->AddInitiator(Endpoint(), Handle(1), reqs, req_infos, nullptr,
                             /*start_mono_us=*/0, TraceContext{})
                .status()
                .code(),
            absl::StatusCode::kInvalidArgument);

  InboundPeer peer_a;
  InboundPeer peer_b;
  ASSERT_NO_FATAL_FAILURE(peer_a.Init(cfg, "127.0.0.1:20025", peer_metrics_));
  ASSERT_NO_FATAL_FAILURE(peer_b.Init(cfg, "127.0.0.1:20026", peer_metrics_));
  ASSERT_NO_FATAL_FAILURE(peer_a.ConnectTo(cfg, self_));
  ASSERT_NO_FATAL_FAILURE(peer_b.ConnectTo(cfg, self_));

  // Register the same Handle independently under each peer's tracker and drop
  // the local references so both posts await completion solely in their
  // per-peer PostTrackers.
  constexpr Handle kSharedHandle(77);
  absl::Notification done_a;
  absl::Notification done_b;
  Status status_a = Status::kInProgress;
  Status status_b = Status::kInProgress;
  {
    auto post_a = tm->AddInitiator(
        peer_a.info.control_plane_listener, kSharedHandle, reqs, req_infos,
        [&](Status s) {
          status_a = s;
          done_a.Notify();
        },
        /*start_mono_us=*/0, TraceContext{});
    ASSERT_TRUE(post_a.ok());
    auto post_b = tm->AddInitiator(
        peer_b.info.control_plane_listener, kSharedHandle, reqs, req_infos,
        [&](Status s) {
          status_b = s;
          done_b.Notify();
        },
        /*start_mono_us=*/0, TraceContext{});
    ASSERT_TRUE(post_b.ok());
  }

  // Disconnecting peer_a fails only peer_a's tracker entry, leaving peer_b's
  // identical Handle intact until peer_b ACKs it.
  peer_a.channels.clear();
  ASSERT_TRUE(done_a.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_EQ(status_a, Status::kFailure);
  EXPECT_FALSE(done_b.HasBeenNotified());

  DataHeader ack{};
  ack.opcode = Opcode::kData;
  ack.handle = kSharedHandle;
  ack.len = 0;
  ack.reqid = ReqId(1);
  ack.index = chunk_t(0);
  std::array<Byte, HeaderUtil::kSize> wire = {};
  HeaderUtil::Serialize(ack, wire);
  ASSERT_EQ(::send(peer_b.channels[0]->GetFd().value(), wire.data(),
                   wire.size(), 0),
            static_cast<ssize_t>(wire.size()));
  ASSERT_TRUE(done_b.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_EQ(status_b, Status::kSuccess);
}

}  // namespace
}  // namespace peregrine::internal::testing
