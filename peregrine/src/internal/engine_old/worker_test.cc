#include "peregrine/src/internal/engine_old/worker.h"

#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/random/random.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/assumptions.h"
#include "peregrine/src/internal/base/hostinfo.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/channel.h"
#include "peregrine/src/internal/channel/channel_test_util.h"
#include "peregrine/src/internal/chunk/header.h"
#include "peregrine/src/internal/metrics/engine_metrics.h"
#include "peregrine/src/internal/request/request_tracker.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_recorder.h"
#include "peregrine/src/internal/util/test_param.h"
#include "peregrine/src/internal/util/test_util.h"
#include "peregrine/src/util/clock.h"
#include "peregrine/src/util/thread.h"
#include "peregrine/src/util/util.h"

namespace peregrine::internal::testing {
namespace {

using TestChannelType::kMemMsg;
using TestChannelType::kMemStream;
using TestChannelType::kTcp;
using TestChannelType::kUdp;
using ::testing::Eq;
using ::testing::Ne;
using ::testing::Pointwise;
using ::testing::Values;

static_assert(assumptions::kBufferIsDividedIntoFixedSizeChunks);
constexpr Handle kHandle(0x1234);
constexpr ReqId kReqId(0xbeef);
constexpr uint32_t kNumChunks = 1024;
constexpr uint32_t kChunkSize = 64;
constexpr uint32_t kLastChunkSize = kChunkSize - 1;
constexpr size_t kBufSize = (kNumChunks - 1) * kChunkSize + kLastChunkSize;
static_assert(kBufSize % kNumChunks != 0);

using Param = ChannelTestParam;

std::string ToString(const ::testing::TestParamInfo<Param>& info) {
  return info.param.ToString();
}

class WorkerTest : public ::testing::TestWithParam<Param> {
 protected:
  WorkerTest()
      : p_(GetParam()),
        src_(kBufSize),
        dst_(kBufSize),
        chs_(CreateTestChannelPair(p_)),
        s_(CreateHostInfo()),
        r_(CreateHostInfo()),
        sndr_(5, s_, std::move(chs_.sndr)),
        rcvr_(0, r_, std::move(chs_.rcvr),
              [this](const Metadata&, const Metadata&) -> absl::Span<Byte> {
                return absl::MakeSpan(dst_);
              }) {
    for (int i = 0; i < kBufSize; ++i) {
      src_[i] = util::Random<Byte>(bitgen_, 0x01, 0xff);
      dst_[i] = Byte(0);
    }
    DCHECK_NE(src_.data(), dst_.data());
  }

  HostInfo CreateHostInfo() {
    if (p_.family == AF_UNSPEC) return {};
    return TestOnly_LocalHostInfo(p_.family, /*tcp=*/true);
  }

  static uint32_t GetChunkSize(uint32_t i) {
    DCHECK_LT(i, kNumChunks);
    return i != kNumChunks - 1 ? kChunkSize : kLastChunkSize;
  }

  PostInfoHeader GenPostInfoHeader() {
    PostInfoHeader info = {};
    info.opcode = Opcode::kPostInfo;
    info.handle = kHandle;
    info.len = kSerializedRequestInfoSize;
    info.peer = Endpoint::Create("127.0.0.1:8080");
    return info;
  }

  RequestInfo GenRequestInfo() {
    RequestInfo req = {};
    req.reqid = kReqId;
    req.nchunks = kNumChunks;
    req.raddr = addr_t(reinterpret_cast<uintptr_t>(dst_.data()));
    req.total_len = kBufSize;
    req.op = Op::kWrite;
    req.recipe.type = RecipeType::kContiguous;
    return req;
  }

  DataHeader GenDataHeader(uint32_t i) {
    static_assert(assumptions::kBufferIsDividedIntoFixedSizeChunks);
    const uint64_t dst_buffer_addr(reinterpret_cast<uint64_t>(dst_.data()));
    const uint64_t offset = static_cast<uint64_t>(i) * kChunkSize;
    const addr_t dst_chunk_addr(dst_buffer_addr + offset);
    DataHeader chunk = {};
    chunk.opcode = Opcode::kData;
    chunk.handle = kHandle;
    chunk.len = GetChunkSize(i);
    chunk.reqid = kReqId;
    chunk.index = chunk_t(i);
    chunk.byte_offset = offset;
    chunk.raddr = dst_chunk_addr;
    return chunk;
  }

 private:
  struct Host {
    EngineMetrics metrics;
    TraceRecorder tracer;
    RequestTracker outgoing;
    RequestTracker incoming;
    WorkerOld worker;
    explicit Host(int id, const HostInfo& self,
                  std::unique_ptr<Channel> channel,
                  ResolveAddrCallback resolve_addr_callback = nullptr)
        : metrics(),
          tracer(TraceConfig{.sample_every_n = 0}),
          outgoing(metrics, tracer),
          incoming(metrics, tracer, /*recv_post_callback=*/nullptr,
                   std::move(resolve_addr_callback)),
          worker(id, self, outgoing, incoming, metrics, tracer,
                 std::move(channel)) {}
  };

 protected:
  const Param p_;
  absl::BitGen bitgen_;
  std::vector<Byte> src_;
  std::vector<Byte> dst_;
  ConnectedChannelPair chs_;
  const HostInfo s_;
  const HostInfo r_;
  Host sndr_;
  Host rcvr_;
};

INSTANTIATE_TEST_SUITE_P(, WorkerTest,
                         // TransportType, Family, Blocking, ErrorRate, Size
                         Values(Param{kTcp, AF_INET, true, 0, 0},
                                Param{kTcp, AF_INET6, true, 0, 0},
                                Param{kUdp, AF_INET, true, 0, 0},
                                Param{kUdp, AF_INET6, true, 0, 0},
                                Param{kMemStream, AF_UNSPEC, true, 0, 0},
                                Param{kMemMsg, AF_UNSPEC, true, 0, 0},
                                Param{kMemMsg, AF_UNSPEC, true, 10, 0},
                                Param{kMemMsg, AF_UNSPEC, true, 30, 0}),
                         ToString);

TEST_P(WorkerTest, SendRecv) {
  // Precondition: dst is different from src.
  ASSERT_THAT(dst_, Pointwise(Ne(), src_));
  const PostInfoHeader info = GenPostInfoHeader();
  const RequestInfo req_info = GenRequestInfo();
  ASSERT_TRUE(sndr_.outgoing.Add(kHandle, util::MonoNowUs(),
                                 /*on_complete=*/nullptr, TraceContext{}));
  ASSERT_TRUE(sndr_.outgoing.AddInitiatorReqs(kHandle, {req_info}));
  absl::Notification done;
  util::Thread s([&]() {
    while (sndr_.outgoing.Check(kHandle) != Status::kSuccess) {
      sndr_.worker.EnqueueInfo(info, {req_info});
      for (int i = 0; i < kNumChunks; ++i) {
        if (sndr_.outgoing.Check(kHandle) == Status::kSuccess) break;
        const uint64_t offset = static_cast<uint64_t>(i) * kChunkSize;
        const Byte* const chunk_src_addr = src_.data() + offset;
        sndr_.worker.EnqueueChunk(chunk_src_addr, GenDataHeader(i));
      }
      absl::SleepFor(absl::Milliseconds(100));
    }
    done.Notify();
  });

  util::Thread r([&]() {
    while (!done.HasBeenNotified()) {
      absl::SleepFor(absl::Milliseconds(100));
    }
  });

  s.join();
  r.join();

  // Postcondition: dst is the same as src.
  EXPECT_THAT(dst_, Pointwise(Eq(), src_));
}

}  // namespace
}  // namespace peregrine::internal::testing
