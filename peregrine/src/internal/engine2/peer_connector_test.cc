#include "peregrine/src/internal/engine2/peer_connector.h"

#include <poll.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <string>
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
#include "peregrine/src/internal/engine2/channel_manager.h"
#include "peregrine/src/internal/engine2/connection_planner.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_event.h"
#include "peregrine/src/internal/trace/trace_recorder.h"

namespace peregrine::internal::engine2 {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::NotNull;

constexpr absl::Duration kWaitTimeout = absl::Seconds(10);

class PeerConnectorTest : public ::testing::Test {
 protected:
  PeerConnectorTest() : tracer_(TraceConfig{.sample_every_n = 0}) {
    self_.control_plane_listener = Endpoint::Create("127.0.0.1:11000");
    self_.tcp_nics = {{.rail_id = 0, .if_name = "lo"}};
  }

  HostInfo self_;
  EngineMetrics metrics_;
  EngineMetrics peer_metrics_;
  TraceRecorder tracer_;
};

TEST_F(PeerConnectorTest, CreateRejectsInvalidArguments) {
  auto dummy = [](const PeerId&) -> absl::StatusOr<HostInfo> {
    return absl::UnavailableError("unused");
  };
  Config invalid_cfg;
  invalid_cfg.num_conns_per_peer = 0;
  EXPECT_EQ(PeerConnector::Create(invalid_cfg, self_, metrics_, tracer_, dummy),
            nullptr);
  EXPECT_EQ(PeerConnector::Create(Config{}, self_, metrics_, tracer_, nullptr),
            nullptr);
}

TEST_F(PeerConnectorTest, RequestConnectDeduplicatesAndRecordsTraceStages) {
  Config cfg;
  cfg.num_conns_per_peer = 2;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:21000");
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
      });

  absl::Mutex mu;
  int lookups = 0;
  std::vector<std::unique_ptr<Channel>> local_channels;
  std::atomic<uint64_t> next_id{1};

  auto connector =
      PeerConnector::Create(cfg, self_, metrics_, tracer_,
                            [&](const PeerId&) -> absl::StatusOr<HostInfo> {
                              absl::MutexLock lock(mu);
                              ++lookups;
                              return peer_info;
                            });
  ASSERT_THAT(connector, NotNull());
  connector->Start(
      [&](const PeerId&, int32_t, std::unique_ptr<Channel> ch) -> ChannelId {
        absl::MutexLock lock(mu);
        local_channels.push_back(std::move(ch));
        return ChannelId(next_id.fetch_add(1));
      },
      [](const PeerId&) {}, [](const PeerId&) {});

  const Handle traced_handle(7);
  connector->RequestConnect(peer_info.control_plane_listener, traced_handle,
                            TraceContext(/*is_traced=*/true));
  connector->RequestConnect(peer_info.control_plane_listener);

  {
    absl::MutexLock lock(mu);
    const auto has_two = [&]() {
      mu.AssertHeld();
      return local_channels.size() >= 2;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&has_two), kWaitTimeout));
  }

  std::vector<TraceStage> stages;
  for (const TraceEvent& ev : tracer_.Buffer().Snapshot()) {
    if (ev.handle == traced_handle.value() &&
        (ev.stage == TraceStage::kConnSetupStart ||
         ev.stage == TraceStage::kGetPeerHostInfoDone ||
         ev.stage == TraceStage::kConnSetupDone)) {
      stages.push_back(ev.stage);
    }
  }
  EXPECT_THAT(stages, ElementsAre(TraceStage::kConnSetupStart,
                                  TraceStage::kGetPeerHostInfoDone,
                                  TraceStage::kConnSetupDone));

  connector->Stop();
  absl::MutexLock lock(mu);
  EXPECT_EQ(lookups, 1);
}

TEST_F(PeerConnectorTest, LookupFailureCallsOnPeerDeadAndAllowsRetry) {
  absl::Mutex mu;
  int lookups = 0;
  int dead_count = 0;

  auto connector =
      PeerConnector::Create(Config{}, self_, metrics_, tracer_,
                            [&](const PeerId&) -> absl::StatusOr<HostInfo> {
                              absl::MutexLock lock(mu);
                              ++lookups;
                              return absl::UnavailableError("unreachable");
                            });
  ASSERT_THAT(connector, NotNull());
  connector->Start(
      [](const PeerId&, int32_t, std::unique_ptr<Channel>) -> ChannelId {
        return kInvalidChannelId;
      },
      [](const PeerId&) {},
      [&](const PeerId&) {
        absl::MutexLock lock(mu);
        ++dead_count;
      });

  const PeerId peer = Endpoint::Create("127.0.0.1:21001");
  // Invalid peer endpoints must be ignored without triggering a lookup.
  connector->RequestConnect(PeerId{});
  connector->RequestConnect(peer);
  {
    absl::MutexLock lock(mu);
    const auto dead1 = [&]() {
      mu.AssertHeld();
      return dead_count >= 1;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&dead1), kWaitTimeout));
  }

  connector->RequestConnect(peer);
  {
    absl::MutexLock lock(mu);
    const auto dead2 = [&]() {
      mu.AssertHeld();
      return dead_count >= 2;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&dead2), kWaitTimeout));
  }

  connector->Stop();
  absl::MutexLock lock(mu);
  EXPECT_EQ(lookups, 2);
}

TEST_F(PeerConnectorTest, InboundArrivalDuringBlockedLookupSkipsOutbound) {
  Config cfg;
  cfg.num_conns_per_peer = 1;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  int peer_accepted = 0;
  absl::Notification peer_outbound_done;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:21002");
  peer_info.tcp_nics = {{.rail_id = 0, .if_name = "lo"}};
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
        ++peer_accepted;
      });

  absl::Notification in_lookup;
  absl::Notification release_lookup;
  absl::Mutex local_mu;
  std::vector<std::unique_ptr<Channel>> local_channels;
  std::atomic<uint64_t> next_id{1};

  auto connector =
      PeerConnector::Create(cfg, self_, metrics_, tracer_,
                            [&](const PeerId&) -> absl::StatusOr<HostInfo> {
                              in_lookup.Notify();
                              release_lookup.WaitForNotification();
                              return peer_info;
                            });
  ASSERT_THAT(connector, NotNull());
  // Ensure the blocked lookup is always unblocked before connector teardown so
  // an early assertion failure cannot deadlock thread join.
  struct ReleaseGuard {
    absl::Notification& n;
    ~ReleaseGuard() {
      if (!n.HasBeenNotified()) n.Notify();
    }
  } release_guard{release_lookup};
  connector->Start(
      [&](const PeerId&, int32_t, std::unique_ptr<Channel> ch) -> ChannelId {
        absl::MutexLock lock(local_mu);
        local_channels.push_back(std::move(ch));
        return ChannelId(next_id.fetch_add(1));
      },
      [](const PeerId&) {}, [](const PeerId&) {});

  connector->RequestConnect(peer_info.control_plane_listener);
  ASSERT_TRUE(in_lookup.WaitForNotificationWithTimeout(kWaitTimeout));

  const std::vector<ConnectionSpec> specs =
      PlanConnections(cfg, peer_info, self_);
  ASSERT_FALSE(specs.empty());
  peer_cm->Connect(specs[0], [&](absl::StatusOr<std::unique_ptr<Channel>> ch) {
    ASSERT_TRUE(ch.ok()) << ch.status();
    absl::MutexLock lock(peer_mu);
    peer_channels.push_back(std::move(*ch));
    peer_outbound_done.Notify();
  });
  ASSERT_TRUE(peer_outbound_done.WaitForNotificationWithTimeout(kWaitTimeout));
  {
    absl::MutexLock lock(local_mu);
    const auto has_one = [&]() {
      local_mu.AssertHeld();
      return !local_channels.empty();
    };
    ASSERT_TRUE(
        local_mu.AwaitWithTimeout(absl::Condition(&has_one), kWaitTimeout));
  }

  release_lookup.Notify();
  absl::SleepFor(absl::Milliseconds(30));

  connector->Stop();
  absl::MutexLock lock(peer_mu);
  EXPECT_EQ(peer_accepted, 0);
}

TEST_F(PeerConnectorTest,
       ChannelDisconnectWaitsForAllClosesReplaysInboundAndAllowsReconnect) {
  Config cfg;
  cfg.num_conns_per_peer = 4;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  int accepted_count = 0;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:21003");
  peer_info.tcp_nics = {{.rail_id = 0, .if_name = "lo"}};
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
        ++accepted_count;
      });

  absl::Mutex mu;
  int lookups = 0;
  int close_requests = 0;
  int dead_count = 0;
  bool dead_before_replayed_inbound = false;
  std::vector<ChannelId> channel_ids;
  std::vector<std::unique_ptr<Channel>> local_channels;
  std::atomic<uint64_t> next_id{1};

  auto connector =
      PeerConnector::Create(cfg, self_, metrics_, tracer_,
                            [&](const PeerId&) -> absl::StatusOr<HostInfo> {
                              absl::MutexLock lock(mu);
                              ++lookups;
                              return peer_info;
                            });
  ASSERT_THAT(connector, NotNull());
  connector->Start(
      [&](const PeerId&, int32_t, std::unique_ptr<Channel> ch) -> ChannelId {
        const ChannelId id(next_id.fetch_add(1));
        absl::MutexLock lock(mu);
        if (channel_ids.size() == 4) {
          dead_before_replayed_inbound = (dead_count == 1);
        }
        channel_ids.push_back(id);
        local_channels.push_back(std::move(ch));
        return id;
      },
      [&](const PeerId&) {
        absl::MutexLock lock(mu);
        ++close_requests;
      },
      [&](const PeerId&) {
        absl::MutexLock lock(mu);
        ++dead_count;
      });

  const PeerId peer = peer_info.control_plane_listener;
  connector->RequestConnect(peer);
  std::vector<ChannelId> gen1_ids;
  {
    absl::MutexLock lock(mu);
    const auto has_four = [&]() {
      mu.AssertHeld();
      return channel_ids.size() >= 4;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&has_four), kWaitTimeout));
    gen1_ids = channel_ids;
  }

  // First close transitions the peer to kClosing and asks the caller to close
  // remaining channels, without firing OnPeerDead until all siblings close.
  connector->OnChannelClosed(peer, gen1_ids[0]);
  {
    absl::MutexLock lock(mu);
    const auto close_requested = [&]() {
      mu.AssertHeld();
      return close_requests >= 1;
    };
    ASSERT_TRUE(
        mu.AwaitWithTimeout(absl::Condition(&close_requested), kWaitTimeout));
    EXPECT_EQ(dead_count, 0);
  }

  // An inbound channel arriving during kClosing is buffered (not attached until
  // teardown finishes), and RequestConnect during kClosing is ignored.
  absl::Notification inbound_done;
  const std::vector<ConnectionSpec> inbound_specs =
      PlanConnections(cfg, peer_info, self_);
  ASSERT_FALSE(inbound_specs.empty());
  peer_cm->Connect(inbound_specs[0],
                   [&](absl::StatusOr<std::unique_ptr<Channel>> ch) {
                     ASSERT_TRUE(ch.ok()) << ch.status();
                     absl::MutexLock lock(peer_mu);
                     peer_channels.push_back(std::move(*ch));
                     inbound_done.Notify();
                   });
  ASSERT_TRUE(inbound_done.WaitForNotificationWithTimeout(kWaitTimeout));
  connector->RequestConnect(peer);
  connector->OnChannelClosed(peer, gen1_ids[1]);
  connector->OnChannelClosed(peer, gen1_ids[2]);
  absl::SleepFor(absl::Milliseconds(20));
  {
    absl::MutexLock lock(mu);
    EXPECT_EQ(close_requests, 1);
    EXPECT_EQ(dead_count, 0);
    EXPECT_EQ(channel_ids.size(), 4);
    EXPECT_EQ(lookups, 1);
  }

  // Closing the final sibling completes teardown (firing OnPeerDead) and then
  // replays the buffered inbound channel onto the clean post-teardown peer.
  connector->OnChannelClosed(peer, gen1_ids[3]);
  ChannelId replayed_id = kInvalidChannelId;
  {
    absl::MutexLock lock(mu);
    const auto replayed = [&]() {
      mu.AssertHeld();
      return dead_count >= 1 && channel_ids.size() >= 5;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&replayed), kWaitTimeout));
    EXPECT_TRUE(dead_before_replayed_inbound);
    replayed_id = channel_ids[4];
  }

  // Closing the replayed channel resets the peer to idle; the next
  // RequestConnect runs a fresh lookup and establishes 4 fresh channels.
  connector->OnChannelClosed(peer, replayed_id);
  {
    absl::MutexLock lock(mu);
    const auto dead_twice = [&]() {
      mu.AssertHeld();
      return dead_count >= 2;
    };
    ASSERT_TRUE(
        mu.AwaitWithTimeout(absl::Condition(&dead_twice), kWaitTimeout));
  }

  connector->RequestConnect(peer);
  std::vector<ChannelId> gen2_ids;
  {
    absl::MutexLock lock(mu);
    const auto has_nine = [&]() {
      mu.AssertHeld();
      return channel_ids.size() >= 9;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&has_nine), kWaitTimeout));
    gen2_ids.assign(channel_ids.begin() + 5, channel_ids.end());
  }

  // A late close from generation 1 must leave generation 2 ready (so
  // RequestConnect stays a no-op with no 3rd lookup), while closing all
  // generation 2 channels tears down generation 2 once.
  connector->OnChannelClosed(peer, gen1_ids[2]);
  connector->RequestConnect(peer);
  for (const ChannelId id : gen2_ids) {
    connector->OnChannelClosed(peer, id);
  }
  {
    absl::MutexLock lock(mu);
    const auto dead_thrice = [&]() {
      mu.AssertHeld();
      return dead_count >= 3;
    };
    ASSERT_TRUE(
        mu.AwaitWithTimeout(absl::Condition(&dead_thrice), kWaitTimeout));
  }

  connector->Stop();
  absl::MutexLock lock(mu);
  EXPECT_EQ(lookups, 2);
  EXPECT_EQ(close_requests, 2);
  EXPECT_EQ(dead_count, 3);
}

TEST_F(PeerConnectorTest, PartialConnectFailureKeepsPeerAlive) {
  Config cfg;
  cfg.num_conns_per_peer = 2;
  cfg.allowed_devices = {"lo"};

  HostInfo local_info;
  local_info.control_plane_listener = Endpoint::Create("127.0.0.1:11004");

  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:21004");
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

  absl::Mutex mu;
  std::vector<std::unique_ptr<Channel>> local_channels;
  int dead_count = 0;
  std::atomic<uint64_t> next_id{1};

  auto connector = PeerConnector::Create(
      cfg, local_info, metrics_, tracer_,
      [&](const PeerId&) -> absl::StatusOr<HostInfo> { return peer_info; });
  ASSERT_THAT(connector, NotNull());
  connector->Start(
      [&](const PeerId&, int32_t, std::unique_ptr<Channel> ch) -> ChannelId {
        absl::MutexLock lock(mu);
        local_channels.push_back(std::move(ch));
        return ChannelId(next_id.fetch_add(1));
      },
      [](const PeerId&) {},
      [&](const PeerId&) {
        absl::MutexLock lock(mu);
        ++dead_count;
      });

  connector->RequestConnect(peer_info.control_plane_listener);
  {
    absl::MutexLock lock(mu);
    const auto has_one = [&]() {
      mu.AssertHeld();
      return !local_channels.empty();
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&has_one), kWaitTimeout));
  }
  const absl::Time deadline = absl::Now() + kWaitTimeout;
  while (metrics_.tcp_connect_failures.Value() < 1 && absl::Now() < deadline) {
    absl::SleepFor(absl::Milliseconds(5));
  }
  ASSERT_EQ(metrics_.tcp_connect_failures.Value(), 1);

  // Open a follow-up inbound channel through the channel manager so that both
  // the connect-failure callback and its queued control event have definitely
  // been processed on the control thread before checking `dead_count`.
  absl::Notification flush_done;
  const std::vector<ConnectionSpec> flush_specs =
      PlanConnections(cfg, peer_info, local_info);
  ASSERT_FALSE(flush_specs.empty());
  peer_cm->Connect(flush_specs[0],
                   [&](absl::StatusOr<std::unique_ptr<Channel>> ch) {
                     ASSERT_TRUE(ch.ok()) << ch.status();
                     absl::MutexLock lock(peer_mu);
                     peer_channels.push_back(std::move(*ch));
                     flush_done.Notify();
                   });
  ASSERT_TRUE(flush_done.WaitForNotificationWithTimeout(kWaitTimeout));
  {
    absl::MutexLock lock(mu);
    const auto has_two = [&]() {
      mu.AssertHeld();
      return local_channels.size() >= 2;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&has_two), kWaitTimeout));
    EXPECT_EQ(dead_count, 0);
  }
  connector->Stop();
}

TEST_F(PeerConnectorTest, InboundChannelMarksPeerReadyWithoutLookup) {
  Config cfg;
  cfg.num_conns_per_peer = 1;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  absl::Notification peer_connected;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:21005");
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel>) {});

  absl::Mutex mu;
  std::vector<PeerId> lookups;
  std::vector<std::unique_ptr<Channel>> local_channels;
  std::atomic<uint64_t> next_id{1};
  auto connector = PeerConnector::Create(
      cfg, self_, metrics_, tracer_,
      [&](const PeerId& peer) -> absl::StatusOr<HostInfo> {
        absl::MutexLock lock(mu);
        lookups.push_back(peer);
        return absl::UnavailableError("should not be called");
      });
  ASSERT_THAT(connector, NotNull());
  connector->Start(
      [&](const PeerId&, int32_t, std::unique_ptr<Channel> ch) -> ChannelId {
        absl::MutexLock lock(mu);
        local_channels.push_back(std::move(ch));
        return ChannelId(next_id.fetch_add(1));
      },
      [](const PeerId&) {}, [](const PeerId&) {});

  const std::vector<ConnectionSpec> specs =
      PlanConnections(cfg, peer_info, self_);
  ASSERT_FALSE(specs.empty());
  peer_cm->Connect(specs[0], [&](absl::StatusOr<std::unique_ptr<Channel>> ch) {
    ASSERT_TRUE(ch.ok()) << ch.status();
    absl::MutexLock lock(peer_mu);
    peer_channels.push_back(std::move(*ch));
    peer_connected.Notify();
  });
  ASSERT_TRUE(peer_connected.WaitForNotificationWithTimeout(kWaitTimeout));
  {
    absl::MutexLock lock(mu);
    const auto has_one = [&]() {
      mu.AssertHeld();
      return !local_channels.empty();
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&has_one), kWaitTimeout));
  }

  connector->RequestConnect(peer_info.control_plane_listener);
  absl::SleepFor(absl::Milliseconds(20));

  connector->Stop();
  absl::MutexLock lock(mu);
  EXPECT_THAT(lookups, IsEmpty());
}

TEST_F(PeerConnectorTest, RequestConnectBeforeStartSucceeds) {
  Config cfg;
  cfg.num_conns_per_peer = 1;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:21006");
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
      });

  absl::Mutex mu;
  std::vector<std::unique_ptr<Channel>> local_channels;
  std::atomic<uint64_t> next_id{1};

  auto connector = PeerConnector::Create(
      cfg, self_, metrics_, tracer_,
      [&](const PeerId&) -> absl::StatusOr<HostInfo> { return peer_info; });
  ASSERT_THAT(connector, NotNull());

  // Queue a connect request before Start() so lookup/control threads
  // immediately race against channel manager startup if Start() orders them
  // wrongly.
  connector->RequestConnect(peer_info.control_plane_listener);
  connector->Start(
      [&](const PeerId&, int32_t, std::unique_ptr<Channel> ch) -> ChannelId {
        absl::MutexLock lock(mu);
        local_channels.push_back(std::move(ch));
        return ChannelId(next_id.fetch_add(1));
      },
      [](const PeerId&) {}, [](const PeerId&) {});

  {
    absl::MutexLock lock(mu);
    const auto has_one = [&]() {
      mu.AssertHeld();
      return !local_channels.empty();
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&has_one), kWaitTimeout));
  }
  connector->Stop();
}

TEST_F(PeerConnectorTest, CapsPendingInboundChannelsWhileClosing) {
  Config cfg;
  cfg.num_conns_per_peer = 1;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:21007");
  peer_info.tcp_nics = {{.rail_id = 0, .if_name = "lo"}};
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
      });

  absl::Mutex mu;
  int close_requests = 0;
  int dead_count = 0;
  std::vector<ChannelId> channel_ids;
  std::vector<std::unique_ptr<Channel>> local_channels;
  std::atomic<uint64_t> next_id{1};

  auto connector = PeerConnector::Create(
      cfg, self_, metrics_, tracer_,
      [&](const PeerId&) -> absl::StatusOr<HostInfo> { return peer_info; });
  ASSERT_THAT(connector, NotNull());
  connector->Start(
      [&](const PeerId&, int32_t, std::unique_ptr<Channel> ch) -> ChannelId {
        const ChannelId id(next_id.fetch_add(1));
        absl::MutexLock lock(mu);
        channel_ids.push_back(id);
        local_channels.push_back(std::move(ch));
        return id;
      },
      [&](const PeerId&) {
        absl::MutexLock lock(mu);
        ++close_requests;
      },
      [&](const PeerId&) {
        absl::MutexLock lock(mu);
        ++dead_count;
      });

  // Establish 2 active channels so closing the first transitions to kClosing.
  const PeerId peer = peer_info.control_plane_listener;
  const std::vector<ConnectionSpec> inbound_specs =
      PlanConnections(cfg, peer_info, self_);
  ASSERT_FALSE(inbound_specs.empty());
  for (int i = 0; i < 2; ++i) {
    absl::Notification done;
    peer_cm->Connect(inbound_specs[0],
                     [&](absl::StatusOr<std::unique_ptr<Channel>> ch) {
                       ASSERT_TRUE(ch.ok()) << ch.status();
                       absl::MutexLock lock(peer_mu);
                       peer_channels.push_back(std::move(*ch));
                       done.Notify();
                     });
    ASSERT_TRUE(done.WaitForNotificationWithTimeout(kWaitTimeout));
  }
  std::vector<ChannelId> initial_ids;
  {
    absl::MutexLock lock(mu);
    const auto has_two = [&]() {
      mu.AssertHeld();
      return channel_ids.size() >= 2;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&has_two), kWaitTimeout));
    initial_ids = channel_ids;
  }

  connector->OnChannelClosed(peer, initial_ids[0]);
  {
    absl::MutexLock lock(mu);
    const auto closing = [&]() {
      mu.AssertHeld();
      return close_requests >= 1;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&closing), kWaitTimeout));
  }

  // Send 4 inbound channels while closing; cap is 2 * num_conns_per_peer = 2.
  // The excess 2 channels are dropped immediately on the control thread, so
  // waiting for EOF on their peer-side sockets guarantees all 4 inbound events
  // have been processed before finishing teardown.
  for (int i = 0; i < 4; ++i) {
    absl::Notification done;
    peer_cm->Connect(inbound_specs[0],
                     [&](absl::StatusOr<std::unique_ptr<Channel>> ch) {
                       ASSERT_TRUE(ch.ok()) << ch.status();
                       absl::MutexLock lock(peer_mu);
                       peer_channels.push_back(std::move(*ch));
                       done.Notify();
                     });
    ASSERT_TRUE(done.WaitForNotificationWithTimeout(kWaitTimeout));
  }
  std::array<pollfd, 4> pfds = {};
  {
    absl::MutexLock lock(peer_mu);
    for (int i = 0; i < 4; ++i) {
      pfds[i].fd = peer_channels[2 + i]->GetFd().value();
      pfds[i].events = POLLIN | POLLHUP;
    }
  }
  int dropped = 0;
  const absl::Time cap_deadline = absl::Now() + kWaitTimeout;
  while (dropped < 2 && absl::Now() < cap_deadline) {
    const int ret = ::poll(pfds.data(), pfds.size(), /*timeout=*/1000);
    if (ret < 0 && errno == EINTR) continue;
    ASSERT_GE(ret, 0);
    for (pollfd& pfd : pfds) {
      if (pfd.fd >= 0 && (pfd.revents & (POLLIN | POLLHUP)) != 0) {
        pfd.fd = -1;
        ++dropped;
      }
    }
  }
  ASSERT_EQ(dropped, 2);

  connector->OnChannelClosed(peer, initial_ids[1]);
  {
    absl::MutexLock lock(mu);
    const auto replayed = [&]() {
      mu.AssertHeld();
      return dead_count >= 1 && channel_ids.size() >= 4;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&replayed), kWaitTimeout));
  }

  connector->Stop();
  absl::MutexLock lock(mu);
  EXPECT_EQ(dead_count, 1);
  EXPECT_EQ(channel_ids.size(), 4);
}

TEST_F(PeerConnectorTest, InvalidatesHostInfoBeforeOnPeerDead) {
  Config cfg;
  cfg.allowed_devices = {"lo"};

  absl::Mutex peer_mu;
  std::vector<std::unique_ptr<Channel>> peer_channels;
  HostInfo peer_info;
  peer_info.control_plane_listener = Endpoint::Create("127.0.0.1:21000");
  peer_info.tcp_nics = {{.rail_id = 0, .if_name = "lo"}};
  auto peer_cm = ChannelManager::Create(cfg, peer_info, peer_metrics_);
  ASSERT_THAT(peer_cm, NotNull());
  peer_cm->Start(
      [&](const PeerId&, int32_t, int32_t, std::unique_ptr<Channel> ch) {
        absl::MutexLock lock(peer_mu);
        peer_channels.push_back(std::move(ch));
      });

  absl::Mutex mu;
  std::vector<std::string> events;
  std::vector<PeerId> invalidated_peers;
  ChannelId next_id(1);
  std::vector<ChannelId> channel_ids;
  bool fail_lookup = false;

  auto connector = PeerConnector::Create(
      cfg, self_, metrics_, tracer_,
      [&](const PeerId&) -> absl::StatusOr<HostInfo> {
        absl::MutexLock lock(mu);
        if (fail_lookup) return absl::UnavailableError("peer down");
        return peer_info;
      },
      [&](const PeerId& peer) {
        absl::MutexLock lock(mu);
        events.push_back("invalidate");
        invalidated_peers.push_back(peer);
      });
  ASSERT_THAT(connector, NotNull());

  connector->Start(
      [&](const PeerId&, int32_t, std::unique_ptr<Channel>) {
        absl::MutexLock lock(mu);
        const ChannelId id = next_id;
        next_id = ChannelId(next_id.value() + 1);
        channel_ids.push_back(id);
        return id;
      },
      [](const PeerId&) {},
      [&](const PeerId&) {
        absl::MutexLock lock(mu);
        events.push_back("dead");
      });

  // 1. Active-channel teardown invalidates cached host info before onPeerDead.
  const PeerId peer = peer_info.control_plane_listener;
  connector->RequestConnect(peer);
  ChannelId established_id = kInvalidChannelId;
  {
    absl::MutexLock lock(mu);
    const auto ready = [&]() {
      mu.AssertHeld();
      return !channel_ids.empty();
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&ready), kWaitTimeout));
    established_id = channel_ids[0];
  }
  connector->OnChannelClosed(peer, established_id);
  {
    absl::MutexLock lock(mu);
    const auto done = [&]() {
      mu.AssertHeld();
      return events.size() >= 2;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&done), kWaitTimeout));
    EXPECT_THAT(events, ElementsAre("invalidate", "dead"));
    EXPECT_THAT(invalidated_peers, ElementsAre(peer));
    events.clear();
    invalidated_peers.clear();
    fail_lookup = true;
  }

  // 2. Setup failure teardown also invalidates before onPeerDead.
  connector->RequestConnect(peer);
  {
    absl::MutexLock lock(mu);
    const auto done = [&]() {
      mu.AssertHeld();
      return events.size() >= 2;
    };
    ASSERT_TRUE(mu.AwaitWithTimeout(absl::Condition(&done), kWaitTimeout));
    EXPECT_THAT(events, ElementsAre("invalidate", "dead"));
    EXPECT_THAT(invalidated_peers, ElementsAre(peer));
  }

  connector->Stop();
}

}  // namespace
}  // namespace peregrine::internal::engine2
