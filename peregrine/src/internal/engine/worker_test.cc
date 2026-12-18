#include "peregrine/src/internal/engine/worker.h"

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
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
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
#include "peregrine/src/internal/engine/active_post.h"
#include "peregrine/src/internal/engine/peer_work_queue.h"
#include "peregrine/src/internal/engine/post.h"
#include "peregrine/src/internal/engine/post_tracker.h"
#include "peregrine/src/internal/engine/tcp_channel_session.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/lib/numa.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"

namespace peregrine::internal::testing {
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

  void FailWrites() { fail_writes_ = true; }

  ssize_t Write(IoVecCursor& iovecs) override {
    if (fail_writes_) return -1;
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
  bool fail_writes_ = false;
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
  ResolveAddrCallback resolve_b = [&](const Metadata&,
                                      const Metadata& req_meta) -> absl::Span<Byte> {
    if (req_meta[0] == 1) return absl::MakeSpan(dst);
    if (req_meta[0] == 2) return absl::MakeSpan(dst2);
    return {};
  };
  PostTracker tracker_a(host_b.control_plane_listener, metrics_a, tracer_a);
  PostTracker tracker_b(host_a.control_plane_listener, metrics_b, tracer_b,
                        /*recv_cb=*/nullptr, &resolve_b);
  PeerWorkQueue queue_a;
  PeerWorkQueue queue_b;

  auto worker_a = Worker::Create(/*id=*/0, /*rail_id=*/0);
  auto worker_b = Worker::Create(/*id=*/1, /*rail_id=*/0);
  ASSERT_NE(worker_a, nullptr);
  ASSERT_NE(worker_b, nullptr);

  worker_a->AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[0]),
      host_b.control_plane_listener, queue_a, tracker_a, metrics_a, tracer_a,
      worker_a->id()));
  worker_b->AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[1]),
      host_a.control_plane_listener, queue_b, tracker_b, metrics_b, tracer_b,
      worker_b->id()));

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
      Handle(1), reqs, req_infos,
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
  worker_a->Wake(host_b.control_plane_listener);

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
      Handle(2), reqs2, req_infos2,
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
  worker_a->Wake(host_b.control_plane_listener);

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
  ResolveAddrCallback resolve_b =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst);
  };
  PostTracker tracker_a(host_b.control_plane_listener, metrics_a, tracer_a);
  PostTracker tracker_b(host_a.control_plane_listener, metrics_b, tracer_b,
                        /*recv_cb=*/nullptr, &resolve_b);
  PeerWorkQueue queue_a;
  PeerWorkQueue queue_b;

  // Sender worker pins to the chosen CPU set; receiver worker exercises
  // graceful fallback on an out-of-range CPU ID.
  auto worker_a = Worker::Create(/*id=*/0, /*rail_id=*/0, target_cpus);
  auto worker_b = Worker::Create(/*id=*/1, /*rail_id=*/0, /*cpu_ids=*/{65535});
  ASSERT_NE(worker_a, nullptr);
  ASSERT_NE(worker_b, nullptr);

  worker_a->AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[0]),
      host_b.control_plane_listener, queue_a, tracker_a, metrics_a, tracer_a,
      worker_a->id()));
  worker_b->AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[1]),
      host_a.control_plane_listener, queue_b, tracker_b, metrics_b, tracer_b,
      worker_b->id()));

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
      Handle(1), reqs, req_infos,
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
  worker_a->Wake(host_b.control_plane_listener);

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
  PostTracker tracker(peer, metrics, tracer);
  PeerWorkQueue queue;

  absl::Notification closed;
  PeerId closed_peer;
  ChannelId closed_id = kInvalidChannelId;
  auto worker = Worker::Create(/*id=*/0, /*rail_id=*/0, /*cpu_ids=*/{},
                               [&](const PeerId& p, ChannelId cid) {
                                 closed_peer = p;
                                 closed_id = cid;
                                 closed.Notify();
                               });
  ASSERT_NE(worker, nullptr);
  const ChannelId id = worker->AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[0]), peer, queue, tracker,
      metrics, tracer, worker->id()));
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
  PostTracker tracker(peer, metrics, tracer);
  PeerWorkQueue queue;

  std::atomic<int> close_count{0};
  {
    auto worker = Worker::Create(
        /*id=*/0, /*rail_id=*/0, /*cpu_ids=*/{}, [&](const PeerId&, ChannelId) {
          close_count.fetch_add(1, std::memory_order_relaxed);
        });
    ASSERT_NE(worker, nullptr);
    worker->AddChannel(std::make_unique<TcpChannelSession>(
        std::make_unique<SocketPairChannel>(fds[0]), peer, queue, tracker,
        metrics, tracer, worker->id()));
    worker->Wake(peer);
  }
  ASSERT_EQ(::close(fds[1]), 0);
  EXPECT_EQ(close_count.load(std::memory_order_relaxed), 0);
}

TEST(WorkerTest, NullChannelReturnsInvalidIdWithoutCallback) {
  std::atomic<int> close_count{0};
  auto worker = Worker::Create(
      /*id=*/0, /*rail_id=*/0, /*cpu_ids=*/{}, [&](const PeerId&, ChannelId) {
        close_count.fetch_add(1, std::memory_order_relaxed);
      });
  ASSERT_NE(worker, nullptr);
  EXPECT_EQ(worker->AddChannel(nullptr), kInvalidChannelId);
  EXPECT_EQ(close_count.load(std::memory_order_relaxed), 0);
}

TEST(WorkerTest, StopIsIdempotentAndRemainsSafeToWakeUntilDestroyed) {
  auto worker = Worker::Create(/*id=*/0, /*rail_id=*/0);
  ASSERT_NE(worker, nullptr);
  worker->Stop();
  worker->Stop();
  worker->Wake(Endpoint::Create("127.0.0.1:10022"));
}

TEST(WorkerTest, CloseChannelClosesOnlyTargetAndInvokesCallbackOnce) {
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
  PostTracker tracker(peer, metrics, tracer);
  PeerWorkQueue queue;

  absl::Mutex mu;
  std::vector<std::pair<PeerId, ChannelId>> closed_events;
  auto worker = Worker::Create(
      /*id=*/0, /*rail_id=*/0, /*cpu_ids=*/{},
      [&](const PeerId& p, ChannelId cid) {
        absl::MutexLock lock(mu);
        closed_events.emplace_back(p, cid);
      });
  ASSERT_NE(worker, nullptr);

  const ChannelId id1 = worker->AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds1[0]), peer, queue, tracker,
      metrics, tracer, worker->id()));
  const ChannelId id2 = worker->AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds2[0]), peer, queue, tracker,
      metrics, tracer, worker->id()));
  EXPECT_NE(id1, kInvalidChannelId);
  EXPECT_NE(id2, kInvalidChannelId);
  EXPECT_NE(id1, id2);

  // Closing channel 1 via `CloseChannel` closes its socket and invokes the
  // close callback once, while duplicate/invalid/unknown closes are no-ops and
  // channel 2 stays open.
  worker->CloseChannel(id1);
  worker->CloseChannel(kInvalidChannelId);
  worker->CloseChannel(ChannelId(999999));
  worker->CloseChannel(id1);

  {
    absl::MutexLock lock(mu);
    const auto has_one = [&]() {
      mu.AssertHeld();
      return !closed_events.empty();
    };
    ASSERT_TRUE(
        mu.AwaitWithTimeout(absl::Condition(&has_one), absl::Seconds(10)));
    EXPECT_EQ(closed_events.size(), 1);
    EXPECT_EQ(closed_events[0].first, peer);
    EXPECT_EQ(closed_events[0].second, id1);
  }

  char byte = 0;
  EXPECT_EQ(::recv(fds1[1], &byte, 1, 0), 0);

  // Channel 2 still reports natural peer disconnects normally.
  ASSERT_EQ(::close(fds2[1]), 0);
  {
    absl::MutexLock lock(mu);
    const auto has_two = [&]() {
      mu.AssertHeld();
      return closed_events.size() >= 2;
    };
    ASSERT_TRUE(
        mu.AwaitWithTimeout(absl::Condition(&has_two), absl::Seconds(10)));
    EXPECT_EQ(closed_events.size(), 2);
    EXPECT_EQ(closed_events[1].first, peer);
    EXPECT_EQ(closed_events[1].second, id2);
  }
  ASSERT_EQ(::close(fds1[1]), 0);
}

TEST(WorkerTest, InlineControlFlushClosesChannelOnWriteFailure) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(
      ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds),
      0);

  const PeerId peer = Endpoint::Create("127.0.0.1:10024");
  std::vector<Byte> dst(64, 0);
  EngineMetrics metrics;
  TraceRecorder tracer(TraceConfig{.sample_every_n = 0});
  ResolveAddrCallback resolve_cb =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst);
  };
  PostTracker tracker(peer, metrics, tracer, /*recv_cb=*/nullptr, &resolve_cb);
  PeerWorkQueue queue;

  absl::Notification closed;
  PeerId closed_peer;
  ChannelId closed_id = kInvalidChannelId;
  auto worker = Worker::Create(/*id=*/0, /*rail_id=*/0, /*cpu_ids=*/{},
                               [&](const PeerId& p, ChannelId cid) {
                                 closed_peer = p;
                                 closed_id = cid;
                                 closed.Notify();
                               });
  ASSERT_NE(worker, nullptr);

  auto channel = std::make_unique<SocketPairChannel>(fds[0]);
  channel->FailWrites();
  const ChannelId id = worker->AddChannel(std::make_unique<TcpChannelSession>(
      std::move(channel), peer, queue, tracker, metrics, tracer, worker->id()));
  ASSERT_NE(id, kInvalidChannelId);

  // Send a valid PostInfo + Data frame so DriveRx queues an ACK and inline
  // FlushControl triggers the write failure path.
  const Handle handle(42);
  const std::vector<RequestInfo> req_infos = {RequestInfo{
      .reqid = ReqId(1),
      .nchunks = 1,
      .raddr = addr_t(0),
      .total_len = dst.size(),
      .op = Op::kWrite,
      .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
  }};
  std::vector<Byte> post_info(
      HeaderUtil::PostInfoFrameSize(req_infos.size()).value());
  ASSERT_TRUE(HeaderUtil::SerializePostInfo(handle, peer, Metadata{}, req_infos,
                                            absl::MakeSpan(post_info)));
  DataHeader data_hdr = {};
  data_hdr.opcode = Opcode::kData;
  data_hdr.handle = handle;
  data_hdr.len = static_cast<uint32_t>(dst.size());
  data_hdr.reqid = ReqId(1);
  data_hdr.index = chunk_t(0);
  data_hdr.byte_offset = 0;
  const std::string data_hdr_wire = HeaderUtil::Serialize(data_hdr);
  std::vector<Byte> wire;
  wire.insert(wire.end(), post_info.begin(), post_info.end());
  wire.insert(wire.end(), data_hdr_wire.begin(), data_hdr_wire.end());
  wire.insert(wire.end(), dst.size(), 0x7E);
  ASSERT_EQ(::write(fds[1], wire.data(), wire.size()),
            static_cast<ssize_t>(wire.size()));

  ASSERT_TRUE(closed.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(closed_peer, peer);
  EXPECT_EQ(closed_id, id);
  ASSERT_EQ(::close(fds[1]), 0);
}

TEST(WorkerTest,
     InlineControlFlushCompletesSimultaneousBidirectionalTransfers) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(
      ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds),
      0);
  // Small socket buffers force partial writes to coincide with incoming RX and
  // inline control flushes in both directions.
  constexpr int kSmallBufBytes = 64 * 1024;
  for (int fd : fds) {
    ASSERT_EQ(::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &kSmallBufBytes,
                           sizeof(kSmallBufBytes)),
              0);
    ASSERT_EQ(::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &kSmallBufBytes,
                           sizeof(kSmallBufBytes)),
              0);
  }

  const PeerId peer_a = Endpoint::Create("127.0.0.1:10031");
  const PeerId peer_b = Endpoint::Create("127.0.0.1:10032");
  const size_t len = 2 * kChunkSize + 777;
  std::vector<Byte> src_ab(len);
  std::vector<Byte> src_ba(len);
  for (size_t i = 0; i < len; ++i) {
    src_ab[i] = static_cast<Byte>((i * 13 + 5) & 0xff);
    src_ba[i] = static_cast<Byte>((i * 29 + 11) & 0xff);
  }
  std::vector<Byte> dst_ab(len, 0);
  std::vector<Byte> dst_ba(len, 0);
  Status status_ab = Status::kInProgress;
  Status status_ba = Status::kInProgress;
  absl::Notification done_ab;
  absl::Notification done_ba;

  EngineMetrics metrics_a;
  EngineMetrics metrics_b;
  TraceRecorder tracer_a(TraceConfig{.sample_every_n = 0});
  TraceRecorder tracer_b(TraceConfig{.sample_every_n = 0});
  ResolveAddrCallback resolve_a =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst_ba);
  };
  ResolveAddrCallback resolve_b =
      [&](const Metadata&, const Metadata&) -> absl::Span<Byte> {
    return absl::MakeSpan(dst_ab);
  };
  PostTracker tracker_a(peer_b, metrics_a, tracer_a, /*recv_cb=*/nullptr,
                        &resolve_a);
  PostTracker tracker_b(peer_a, metrics_b, tracer_b, /*recv_cb=*/nullptr,
                        &resolve_b);
  PeerWorkQueue queue_a;
  PeerWorkQueue queue_b;

  auto worker_a = Worker::Create(/*id=*/0, /*rail_id=*/0);
  auto worker_b = Worker::Create(/*id=*/1, /*rail_id=*/0);
  ASSERT_NE(worker_a, nullptr);
  ASSERT_NE(worker_b, nullptr);

  worker_a->AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[0]), peer_b, queue_a, tracker_a,
      metrics_a, tracer_a, worker_a->id()));
  worker_b->AddChannel(std::make_unique<TcpChannelSession>(
      std::make_unique<SocketPairChannel>(fds[1]), peer_a, queue_b, tracker_b,
      metrics_b, tracer_b, worker_b->id()));

  const uint32_t nchunks = static_cast<uint32_t>((len - 1) / kChunkSize + 1);
  auto enqueue = [&](PostTracker& tracker, PeerWorkQueue& queue,
                     const PeerId& self, const PeerId& remote, Handle handle,
                     Byte* src, Byte* dst, Status& out_status,
                     absl::Notification& done) {
    const std::vector<Request> reqs = {
        {.op = Op::kWrite, .laddr = src, .raddr = dst, .len = len}};
    const std::vector<RequestInfo> req_infos = {RequestInfo{
        .reqid = ReqId(1),
        .nchunks = nchunks,
        .raddr = addr_t(0),
        .total_len = len,
        .op = Op::kWrite,
        .recipe = Recipe{.type = RecipeType::kContiguous, .params = {}},
    }};
    auto state = tracker.AddInitiator(
        handle, reqs, req_infos,
        [&](Status s) {
          out_status = s;
          done.Notify();
        },
        /*start_mono_us=*/0, TraceContext{});
    ASSERT_TRUE(state.ok());
    std::vector<Byte> post_info(
        HeaderUtil::PostInfoFrameSize(req_infos.size()).value());
    ASSERT_TRUE(HeaderUtil::SerializePostInfo(
        handle, self, Metadata{}, req_infos, absl::MakeSpan(post_info)));
    (*state)->SetPostInfo(std::move(post_info));
    queue.Enqueue(std::move(*state));
  };

  enqueue(tracker_a, queue_a, peer_a, peer_b, Handle(1), src_ab.data(),
          dst_ab.data(), status_ab, done_ab);
  enqueue(tracker_b, queue_b, peer_b, peer_a, Handle(2), src_ba.data(),
          dst_ba.data(), status_ba, done_ba);

  worker_a->Wake(peer_b);
  worker_b->Wake(peer_a);

  ASSERT_TRUE(done_ab.WaitForNotificationWithTimeout(absl::Seconds(10)));
  ASSERT_TRUE(done_ba.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(status_ab, Status::kSuccess);
  EXPECT_EQ(status_ba, Status::kSuccess);
  EXPECT_EQ(dst_ab, src_ab);
  EXPECT_EQ(dst_ba, src_ba);
}

}  // namespace
}  // namespace peregrine::internal::testing
