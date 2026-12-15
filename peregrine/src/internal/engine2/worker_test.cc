#include "peregrine/src/internal/engine2/worker.h"

#include <sched.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/channel/channel_type.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/chunk/header_flatbuf.h"
#include "peregrine/src/internal/engine2/active_post.h"
#include "peregrine/src/internal/engine2/peer_work_queue.h"
#include "peregrine/src/internal/engine2/post.h"
#include "peregrine/src/internal/engine2/post_tracker.h"
#include "peregrine/src/internal/engine2/tcp_channel_session.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/lib/numa.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"

namespace peregrine::internal::engine2 {
namespace {

// Non-blocking stream `Channel` backed by a real kernel `socketpair` fd.
class SocketPairChannel final : public Channel {
 public:
  explicit SocketPairChannel(int fd) : fd_(fd) {}
  ~SocketPairChannel() override {
    if (fd_ >= 0) ::close(fd_);
  }

  ChannelType Type() const override { return ChannelType::kTCP; }
  bool IsBlocking() const override { return false; }
  fd_t GetFd() const override { return fd_t(fd_); }

  ssize_t Write(IoVecCursor& iovecs) override {
    const absl::Span<const IoVec> span = iovecs.RemainingSpan();
    const ssize_t n = ::writev(fd_, span.data(), static_cast<int>(span.size()));
    if (n > 0) {
      iovecs.Advance(static_cast<size_t>(n));
      return n;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      return 0;
    }
    return -1;
  }

  ssize_t Read(IoVecCursor& iovecs) override {
    const absl::Span<const IoVec> span = iovecs.RemainingSpan();
    const ssize_t n = ::readv(fd_, span.data(), static_cast<int>(span.size()));
    if (n > 0) {
      iovecs.Advance(static_cast<size_t>(n));
      return n;
    }
    if (n == 0) return 0;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
    return -1;
  }

  ssize_t Discard(size_t len) override {
    std::vector<Byte> buf(std::min<size_t>(len, 64 * 1024));
    const ssize_t n = ::read(fd_, buf.data(), buf.size());
    if (n >= 0) return n;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
    return -1;
  }

  void Shutdown() override {
    if (fd_ >= 0) ::shutdown(fd_, SHUT_WR);
  }
  std::string ToString() const override { return "socketpair"; }

 private:
  int fd_;
};

TEST(WorkerTest, TransfersMultiChunkPostOverSocketPair) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(
      ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds),
      0);

  HostInfo host_a;
  host_a.control_plane_listener = Endpoint::Create("127.0.0.1:10001");
  HostInfo host_b;
  host_b.control_plane_listener = Endpoint::Create("127.0.0.1:10002");

  const size_t len = kChunkSize * 2 + 777;
  std::vector<Byte> src(len);
  for (size_t i = 0; i < len; ++i) src[i] = static_cast<Byte>((i * 17) & 0xff);
  std::vector<Byte> dst(len, 0);
  std::vector<Byte> src2(64 * 1024, 0xAB);
  std::vector<Byte> dst2(src2.size(), 0);

  EngineMetrics metrics_a;
  EngineMetrics metrics_b;
  TraceRecorder tracer_a(TraceConfig{.sample_every_n = 0});
  TraceRecorder tracer_b(TraceConfig{.sample_every_n = 0});
  PostTracker tracker_a(metrics_a, tracer_a);
  PostTracker tracker_b(
      metrics_b, tracer_b, /*recv_cb=*/nullptr,
      [&](const Metadata&, const Metadata& req_meta) -> absl::Span<Byte> {
        if (req_meta[0] == 1) return absl::MakeSpan(dst);
        if (req_meta[0] == 2) return absl::MakeSpan(dst2);
        return {};
      });
  PeerWorkQueue queue_a;
  PeerWorkQueue queue_b;

  Worker worker_a(/*id=*/0, /*rail_id=*/0);
  Worker worker_b(/*id=*/1, /*rail_id=*/0);

  worker_a.AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[0]),
      host_b.control_plane_listener, queue_a, tracker_a, metrics_a, tracer_a,
      worker_a.id()));
  worker_b.AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[1]),
      host_a.control_plane_listener, queue_b, tracker_b, metrics_b, tracer_b,
      worker_b.id()));

  const uint32_t nchunks = static_cast<uint32_t>((len - 1) / kChunkSize + 1);
  Metadata meta1 = {};
  meta1[0] = 1;
  std::vector<Request> reqs = {{
      .op = Op::kWrite,
      .laddr = src.data(),
      .raddr = dst.data(),
      .len = len,
      .metadata = meta1,
  }};
  std::vector<RequestInfo> req_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = nchunks,
      .raddr = addr_t(0),
      .total_len = len,
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
      .metadata = meta1,
  }};

  absl::Notification done;
  Status final_status = Status::kInProgress;
  auto state1 = tracker_a.AddInitiator(
      Handle(1), host_b.control_plane_listener, reqs, req_infos,
      [&](Status s) {
        final_status = s;
        done.Notify();
      },
      /*start_mono_us=*/0, TraceContext{});
  ASSERT_TRUE(state1.ok());

  std::vector<Byte> post_info(
      HeaderUtil::PostInfoFrameSize(req_infos.size()).value());
  ASSERT_TRUE(HeaderUtil::SerializePostInfo(
      (*state1)->handle(), host_a.control_plane_listener, Metadata{}, req_infos,
      absl::MakeSpan(post_info)));
  (*state1)->SetPostInfo(std::move(post_info));
  queue_a.Enqueue(std::move(*state1));
  worker_a.Wake(host_b.control_plane_listener);

  ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(final_status, Status::kSuccess);
  EXPECT_EQ(dst, src);

  // Second targeted wake after the worker has gone idle exercises waking an
  // already-registered session by its peer ID.
  Metadata meta2 = {};
  meta2[0] = 2;
  std::vector<Request> reqs2 = {{
      .op = Op::kWrite,
      .laddr = src2.data(),
      .raddr = dst2.data(),
      .len = src2.size(),
      .metadata = meta2,
  }};
  std::vector<RequestInfo> req_infos2 = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = src2.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
      .metadata = meta2,
  }};
  absl::Notification done2;
  Status final_status2 = Status::kInProgress;
  auto state2 = tracker_a.AddInitiator(
      Handle(2), host_b.control_plane_listener, reqs2, req_infos2,
      [&](Status s) {
        final_status2 = s;
        done2.Notify();
      },
      /*start_mono_us=*/0, TraceContext{});
  ASSERT_TRUE(state2.ok());

  std::vector<Byte> post_info2(
      HeaderUtil::PostInfoFrameSize(req_infos2.size()).value());
  ASSERT_TRUE(HeaderUtil::SerializePostInfo(
      (*state2)->handle(), host_a.control_plane_listener, Metadata{},
      req_infos2, absl::MakeSpan(post_info2)));
  (*state2)->SetPostInfo(std::move(post_info2));
  queue_a.Enqueue(std::move(*state2));
  worker_a.Wake(host_b.control_plane_listener);

  ASSERT_TRUE(done2.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(final_status2, Status::kSuccess);
  EXPECT_EQ(dst2, src2);
  EXPECT_EQ(metrics_a.write.bytes.Value(), len + src2.size());
  EXPECT_EQ(metrics_a.write.errors.Value(), 0);
}

TEST(WorkerTest, PinsWorkerThreadToConfiguredCpuSet) {
  std::vector<int> target_cpus;
  for (int node = 0; node < 64; ++node) {
    const std::vector<int> cpus = GetNumaCpus(node);
    if (!cpus.empty()) {
      target_cpus.push_back(cpus.front());
      if (cpus.size() >= 2) target_cpus.push_back(cpus.back());
      break;
    }
  }
  ASSERT_FALSE(target_cpus.empty());

  int fds[2] = {-1, -1};
  ASSERT_EQ(
      ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds),
      0);

  HostInfo host_a;
  host_a.control_plane_listener = Endpoint::Create("127.0.0.1:10011");
  HostInfo host_b;
  host_b.control_plane_listener = Endpoint::Create("127.0.0.1:10012");

  std::vector<Byte> src(1024, 0x42);
  std::vector<Byte> dst(src.size(), 0);

  EngineMetrics metrics_a;
  EngineMetrics metrics_b;
  TraceRecorder tracer_a(TraceConfig{.sample_every_n = 0});
  TraceRecorder tracer_b(TraceConfig{.sample_every_n = 0});
  PostTracker tracker_a(metrics_a, tracer_a);
  PostTracker tracker_b(
      metrics_b, tracer_b, /*recv_cb=*/nullptr,
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
        return absl::MakeSpan(dst);
      });
  PeerWorkQueue queue_a;
  PeerWorkQueue queue_b;

  // Sender worker pins to the chosen CPU set; receiver worker exercises
  // graceful fallback on an out-of-range CPU ID.
  Worker worker_a(/*id=*/0, /*rail_id=*/0, target_cpus);
  Worker worker_b(/*id=*/1, /*rail_id=*/0, /*cpu_ids=*/{65535});

  worker_a.AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[0]),
      host_b.control_plane_listener, queue_a, tracker_a, metrics_a, tracer_a,
      worker_a.id()));
  worker_b.AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[1]),
      host_a.control_plane_listener, queue_b, tracker_b, metrics_b, tracer_b,
      worker_b.id()));

  std::vector<Request> reqs = {{
      .op = Op::kWrite,
      .laddr = src.data(),
      .raddr = dst.data(),
      .len = src.size(),
  }};
  std::vector<RequestInfo> req_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = src.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};

  absl::Notification done;
  int running_cpu = -1;
  std::vector<int> worker_cpus;
  auto state = tracker_a.AddInitiator(
      Handle(1), host_b.control_plane_listener, reqs, req_infos,
      [&](Status) {
        // Completion callback runs on the sender worker's epoll thread on ACK.
        running_cpu = ::sched_getcpu();
        worker_cpus = GetAllowedCpus();
        done.Notify();
      },
      /*start_mono_us=*/0, TraceContext{});
  ASSERT_TRUE(state.ok());

  std::vector<Byte> post_info(
      HeaderUtil::PostInfoFrameSize(req_infos.size()).value());
  ASSERT_TRUE(HeaderUtil::SerializePostInfo(
      (*state)->handle(), host_a.control_plane_listener, Metadata{}, req_infos,
      absl::MakeSpan(post_info)));
  (*state)->SetPostInfo(std::move(post_info));
  queue_a.Enqueue(std::move(*state));
  worker_a.Wake(host_b.control_plane_listener);

  ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(dst, src);
  EXPECT_TRUE(
      std::binary_search(target_cpus.begin(), target_cpus.end(), running_cpu));
  EXPECT_EQ(worker_cpus, target_cpus);
}

TEST(WorkerTest, InvokesOnChannelClosedWhenPeerDisconnects) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(
      ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds),
      0);

  const PeerId peer = Endpoint::Create("127.0.0.1:10021");
  EngineMetrics metrics;
  TraceRecorder tracer(TraceConfig{.sample_every_n = 0});
  PostTracker tracker(metrics, tracer);
  PeerWorkQueue queue;

  absl::Notification closed;
  PeerId closed_peer;
  ChannelId closed_id = kInvalidChannelId;
  Worker worker(/*id=*/0, /*rail_id=*/0, /*cpu_ids=*/{},
                [&](const PeerId& p, ChannelId cid) {
                  closed_peer = p;
                  closed_id = cid;
                  closed.Notify();
                });
  const ChannelId id = worker.AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[0]), peer, queue, tracker,
      metrics, tracer, worker.id()));
  EXPECT_NE(id, kInvalidChannelId);
  ASSERT_EQ(::close(fds[1]), 0);

  ASSERT_TRUE(closed.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(closed_peer, peer);
  EXPECT_EQ(closed_id, id);
}

TEST(WorkerTest, DestructorDoesNotInvokeOnChannelClosed) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(
      ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds),
      0);

  const PeerId peer = Endpoint::Create("127.0.0.1:10022");
  EngineMetrics metrics;
  TraceRecorder tracer(TraceConfig{.sample_every_n = 0});
  PostTracker tracker(metrics, tracer);
  PeerWorkQueue queue;

  std::atomic<int> close_count{0};
  {
    Worker worker(/*id=*/0, /*rail_id=*/0, /*cpu_ids=*/{},
                  [&](const PeerId&, ChannelId) {
                    close_count.fetch_add(1, std::memory_order_relaxed);
                  });
    worker.AddChannel(std::make_unique<TcpChannelSession>(
        std::make_unique<SocketPairChannel>(fds[0]), peer, queue, tracker,
        metrics, tracer, worker.id()));
    worker.Wake(peer);
  }
  ASSERT_EQ(::close(fds[1]), 0);
  EXPECT_EQ(close_count.load(std::memory_order_relaxed), 0);
}

TEST(WorkerTest, NullChannelReturnsInvalidIdWithoutCallback) {
  std::atomic<int> close_count{0};
  Worker worker(/*id=*/0, /*rail_id=*/0, /*cpu_ids=*/{},
                [&](const PeerId&, ChannelId) {
                  close_count.fetch_add(1, std::memory_order_relaxed);
                });
  EXPECT_EQ(worker.AddChannel(nullptr), kInvalidChannelId);
  EXPECT_EQ(close_count.load(std::memory_order_relaxed), 0);
}

TEST(WorkerTest, StopIsIdempotentAndRemainsSafeToWakeUntilDestroyed) {
  Worker worker(/*id=*/0, /*rail_id=*/0);
  worker.Stop();
  worker.Stop();
  worker.Wake(Endpoint::Create("127.0.0.1:10022"));
}

TEST(WorkerTest, CloseChannelClosesOnlyTargetWithoutInvokingCallback) {
  int fds1[2] = {-1, -1};
  int fds2[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                         fds1),
            0);
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                         fds2),
            0);

  const PeerId peer = Endpoint::Create("127.0.0.1:10023");
  EngineMetrics metrics;
  TraceRecorder tracer(TraceConfig{.sample_every_n = 0});
  PostTracker tracker(metrics, tracer);
  PeerWorkQueue queue;

  std::atomic<int> close_count{0};
  absl::Notification closed;
  PeerId closed_peer;
  ChannelId closed_id = kInvalidChannelId;
  Worker worker(/*id=*/0, /*rail_id=*/0, /*cpu_ids=*/{},
                [&](const PeerId& p, ChannelId cid) {
                  closed_peer = p;
                  closed_id = cid;
                  close_count.fetch_add(1, std::memory_order_relaxed);
                  if (!closed.HasBeenNotified()) closed.Notify();
                });

  const ChannelId id1 = worker.AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds1[0]), peer, queue, tracker,
      metrics, tracer, worker.id()));
  const ChannelId id2 = worker.AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds2[0]), peer, queue, tracker,
      metrics, tracer, worker.id()));
  EXPECT_NE(id1, kInvalidChannelId);
  EXPECT_NE(id2, kInvalidChannelId);
  EXPECT_NE(id1, id2);

  // Closing channel 1 via `CloseChannel` closes its socket without firing its
  // close callback, while leaving channel 2 untouched.
  worker.CloseChannel(id1);
  // Closing invalid, unknown, or already-closed IDs is a no-op.
  worker.CloseChannel(kInvalidChannelId);
  worker.CloseChannel(ChannelId(999999));
  worker.CloseChannel(id1);

  char byte = 0;
  bool peer1_eof = false;
  const absl::Time deadline = absl::Now() + absl::Seconds(10);
  while (!peer1_eof && absl::Now() < deadline) {
    const ssize_t n = ::recv(fds1[1], &byte, 1, 0);
    if (n == 0) {
      peer1_eof = true;
    } else {
      absl::SleepFor(absl::Milliseconds(5));
    }
  }
  EXPECT_TRUE(peer1_eof);
  EXPECT_EQ(close_count.load(std::memory_order_relaxed), 0);
  EXPECT_FALSE(closed.HasBeenNotified());

  // Channel 2 still reports natural peer disconnects normally.
  ASSERT_EQ(::close(fds2[1]), 0);
  ASSERT_TRUE(closed.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(close_count.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(closed_peer, peer);
  EXPECT_EQ(closed_id, id2);
  ASSERT_EQ(::close(fds1[1]), 0);
}

}  // namespace
}  // namespace peregrine::internal::engine2
