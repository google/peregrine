#include "peregrine/test/cluster/node/cluster_node.h"

#include <sys/socket.h>
#include <unistd.h>

#include <filesystem>  // NOLINT(build/c++17)
#include <fstream>
#include <istream>
#include <iterator>
#include <memory>
#include <ostream>
#include <streambuf>
#include <string>
#include <string_view>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "peregrine/src/util/thread.h"
#include "peregrine/src/util/util.h"
#include "peregrine/test/cluster/node/config.h"
#include "peregrine/test/cluster/node/control_channel.h"
#include "peregrine/test/cluster/node/metrics.h"
#include "peregrine/test/workloads/serial_fixed_write.h"

namespace peregrine::cluster {
namespace {

using ::testing::HasSubstr;

// Simple thread-safe line pipe for driving ControlChannel in-process.
class InMemoryPipe : public std::streambuf {
 public:
  void WriteLine(std::string_view line) {
    absl::MutexLock lock(mu_);
    lines_.emplace_back(line);
    lines_.back().push_back('\n');
  }

  void Close() {
    absl::MutexLock lock(mu_);
    closed_ = true;
  }

 protected:
  int_type underflow() override {
    absl::MutexLock lock(mu_);
    auto has_data_or_closed = [this]() { return !lines_.empty() || closed_; };
    mu_.Await(absl::Condition(&has_data_or_closed));
    if (lines_.empty()) {
      return traits_type::eof();
    }
    current_ = lines_.front();
    lines_.erase(lines_.begin());
    setg(current_.data(), current_.data(), current_.data() + current_.size());
    return traits_type::to_int_type(*gptr());
  }

 private:
  absl::Mutex mu_;
  std::vector<std::string> lines_;
  std::string current_;
  bool closed_ = false;
};

class PipeOStream : public std::streambuf {
 public:
  explicit PipeOStream(InMemoryPipe* pipe) : pipe_(pipe) {}

 protected:
  int_type overflow(int_type ch) override {
    if (ch != traits_type::eof()) {
      char c = traits_type::to_char_type(ch);
      if (c == '\n') {
        pipe_->WriteLine(buf_);
        buf_.clear();
      } else {
        buf_.push_back(c);
      }
    }
    return ch;
  }

 private:
  InMemoryPipe* pipe_;
  std::string buf_;
};

void RunFanInLoopbackTest(bool share_buffer) {
  NodeConfig server_cfg;
  server_cfg.ip = "127.0.0.1";
  server_cfg.num_instances = 2;
  server_cfg.base_control_port = util::FindFreePort(AF_INET, /*tcp=*/true);
  server_cfg.num_conns = 1;
  server_cfg.workload_generator =
      std::make_shared<workloads::SerialFixedWrite>(1);
  server_cfg.share_buffer = share_buffer;
  server_cfg.metrics_interval = absl::ZeroDuration();

  InMemoryPipe server_in_buf;
  std::istream server_in(&server_in_buf);
  InMemoryPipe server_out_buf;
  std::istream server_out_reader(&server_out_buf);
  PipeOStream server_out_writer(&server_out_buf);
  std::ostream server_out(&server_out_writer);
  ControlChannel server_channel(server_in, server_out);

  util::Thread server_thread([&]() {
    EXPECT_TRUE(ClusterNode::Run(server_cfg, server_channel).ok());
    server_out_buf.Close();
  });

  std::string server_ready_line;
  ASSERT_TRUE(std::getline(server_out_reader, server_ready_line));
  auto server_targets_or = ParseNodeReadyLine(server_ready_line);
  ASSERT_TRUE(server_targets_or.ok()) << server_targets_or.status();
  ASSERT_EQ(server_targets_or->size(), 2);
  if (share_buffer) {
    EXPECT_EQ((*server_targets_or)[0].raddr, (*server_targets_or)[1].raddr);
  } else {
    EXPECT_NE((*server_targets_or)[0].raddr, (*server_targets_or)[1].raddr);
  }

  NodeConfig client_cfg;
  client_cfg.ip = "127.0.0.1";
  client_cfg.num_instances = 4;
  client_cfg.base_control_port = util::FindFreePort(AF_INET, /*tcp=*/true);
  client_cfg.num_conns = 1;
  client_cfg.workload_generator =
      std::make_shared<workloads::SerialFixedWrite>(1);
  client_cfg.targets = *server_targets_or;
  client_cfg.traffic_pattern = TrafficPattern::kAllToAll;
  client_cfg.num_xfers = 1;
  client_cfg.share_buffer = share_buffer;
  client_cfg.metrics_interval = absl::ZeroDuration();

  InMemoryPipe client_in_buf;
  std::istream client_in(&client_in_buf);
  InMemoryPipe client_out_buf;
  std::istream client_out_reader(&client_out_buf);
  PipeOStream client_out_writer(&client_out_buf);
  std::ostream client_out(&client_out_writer);
  ControlChannel client_channel(client_in, client_out);

  util::Thread client_thread([&]() {
    EXPECT_TRUE(ClusterNode::Run(client_cfg, client_channel).ok());
    client_out_buf.Close();
  });

  std::string client_ready_line;
  ASSERT_TRUE(std::getline(client_out_reader, client_ready_line));
  ASSERT_THAT(client_ready_line, HasSubstr(kNodeReadyPrefix));

  server_in_buf.WriteLine(kStartCommand);
  client_in_buf.WriteLine(kStartCommand);

  std::string workload_done_line;
  ASSERT_TRUE(std::getline(client_out_reader, workload_done_line));
  EXPECT_THAT(workload_done_line, HasSubstr(kWorkloadDonePrefix));
  EXPECT_THAT(workload_done_line, HasSubstr(R"("bytes":8,"errors":0)"));
  EXPECT_THAT(workload_done_line, HasSubstr(R"("count":8)"));

  client_in_buf.WriteLine(kStopCommand);
  server_in_buf.WriteLine(kStopCommand);

  std::string client_done_line;
  ASSERT_TRUE(std::getline(client_out_reader, client_done_line));
  EXPECT_THAT(client_done_line, HasSubstr("PEREGRINE_NODE_DONE "));

  std::string server_done_line;
  ASSERT_TRUE(std::getline(server_out_reader, server_done_line));
  EXPECT_THAT(server_done_line, HasSubstr("PEREGRINE_NODE_DONE "));
  EXPECT_THAT(server_done_line, HasSubstr(R"("rpc_requests_received":8)"));

  client_thread.join();
  server_thread.join();
}

TEST(ClusterNodeTest, MultiInstanceFanInOnLoopbackSharedBuffer) {
  RunFanInLoopbackTest(/*share_buffer=*/true);
}

TEST(ClusterNodeTest, MultiInstanceFanInOnLoopbackPerInstanceBuffers) {
  RunFanInLoopbackTest(/*share_buffer=*/false);
}

TEST(ClusterNodeTest, ExportsChromeTraceJsonForActiveInstancesOnly) {
  const std::filesystem::path tmp_root =
      std::filesystem::temp_directory_path() /
      absl::StrCat("peregrine_cluster_node_trace_test_", getpid());
  std::filesystem::remove_all(tmp_root);
  const std::filesystem::path server_trace_dir = tmp_root / "server_traces";
  const std::filesystem::path client_trace_dir = tmp_root / "client_traces";

  NodeConfig server_cfg;
  server_cfg.ip = "127.0.0.1";
  server_cfg.num_instances = 1;
  server_cfg.base_control_port = util::FindFreePort(AF_INET, /*tcp=*/true);
  server_cfg.num_conns = 1;
  server_cfg.workload_generator =
      std::make_shared<workloads::SerialFixedWrite>(1);
  server_cfg.metrics_interval = absl::ZeroDuration();
  server_cfg.trace_every_n = 1;
  server_cfg.trace_dir = server_trace_dir.string();

  InMemoryPipe server_in_buf;
  std::istream server_in(&server_in_buf);
  InMemoryPipe server_out_buf;
  std::istream server_out_reader(&server_out_buf);
  PipeOStream server_out_writer(&server_out_buf);
  std::ostream server_out(&server_out_writer);
  ControlChannel server_channel(server_in, server_out);

  util::Thread server_thread([&]() {
    EXPECT_TRUE(ClusterNode::Run(server_cfg, server_channel).ok());
    server_out_buf.Close();
  });

  std::string server_ready_line;
  ASSERT_TRUE(std::getline(server_out_reader, server_ready_line));
  auto server_targets_or = ParseNodeReadyLine(server_ready_line);
  ASSERT_TRUE(server_targets_or.ok()) << server_targets_or.status();

  NodeConfig client_cfg;
  client_cfg.ip = "127.0.0.1";
  client_cfg.num_instances = 2;
  client_cfg.node_index = 3;
  client_cfg.base_control_port = util::FindFreePort(AF_INET, /*tcp=*/true);
  client_cfg.num_conns = 1;
  client_cfg.workload_generator =
      std::make_shared<workloads::SerialFixedWrite>(1);
  client_cfg.targets = *server_targets_or;
  client_cfg.traffic_pattern = TrafficPattern::kAllToAll;
  client_cfg.num_xfers = 1;
  client_cfg.metrics_interval = absl::ZeroDuration();
  client_cfg.trace_every_n = 1;
  client_cfg.trace_dir = client_trace_dir.string();

  InMemoryPipe client_in_buf;
  std::istream client_in(&client_in_buf);
  InMemoryPipe client_out_buf;
  std::istream client_out_reader(&client_out_buf);
  PipeOStream client_out_writer(&client_out_buf);
  std::ostream client_out(&client_out_writer);
  ControlChannel client_channel(client_in, client_out);

  util::Thread client_thread([&]() {
    EXPECT_TRUE(ClusterNode::Run(client_cfg, client_channel).ok());
    client_out_buf.Close();
  });

  std::string client_ready_line;
  ASSERT_TRUE(std::getline(client_out_reader, client_ready_line));
  ASSERT_THAT(client_ready_line, HasSubstr(kNodeReadyPrefix));

  server_in_buf.WriteLine(kStartCommand);
  client_in_buf.WriteLine(kStartCommand);

  std::string workload_done_line;
  ASSERT_TRUE(std::getline(client_out_reader, workload_done_line));
  EXPECT_THAT(workload_done_line, HasSubstr(kWorkloadDonePrefix));

  client_in_buf.WriteLine(kStopCommand);
  server_in_buf.WriteLine(kStopCommand);

  std::string client_done_line;
  ASSERT_TRUE(std::getline(client_out_reader, client_done_line));
  EXPECT_THAT(client_done_line, HasSubstr(kNodeDonePrefix));

  std::string server_done_line;
  ASSERT_TRUE(std::getline(server_out_reader, server_done_line));
  EXPECT_THAT(server_done_line, HasSubstr(kNodeDonePrefix));

  client_thread.join();
  server_thread.join();

  EXPECT_FALSE(std::filesystem::exists(server_trace_dir));
  for (const char* filename : {"node_3_inst_0.json", "node_3_inst_1.json"}) {
    const std::filesystem::path trace_path = client_trace_dir / filename;
    ASSERT_TRUE(std::filesystem::exists(trace_path)) << trace_path;
    std::ifstream in(trace_path);
    const std::string content((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    EXPECT_THAT(content, HasSubstr(R"("traceEvents")")) << filename;
    EXPECT_THAT(content, HasSubstr("TransportImpl::Post")) << filename;
    EXPECT_THAT(content, HasSubstr(R"("ph":"X")")) << filename;
  }

  std::filesystem::remove_all(tmp_root);
}

TEST(ClusterNodeTest, StepwiseCreateRunWorkloadAndInMemoryTraces) {
  NodeConfig server_cfg{
      .ip = "127.0.0.1",
      .num_instances = 2,
      .base_control_port = util::FindFreePort(AF_INET, /*tcp=*/true),
      .workload_generator = std::make_shared<workloads::SerialFixedWrite>(16),
      .metrics_interval = absl::ZeroDuration(),
      .trace_every_n = 1,
  };
  NodeConfig client_cfg{
      .ip = "127.0.0.1",
      .num_instances = 3,
      .node_index = 1,
      .base_control_port = util::FindFreePort(AF_INET, /*tcp=*/true),
      .workload_generator = std::make_shared<workloads::SerialFixedWrite>(16),
      .num_xfers = 2,
      .metrics_interval = absl::ZeroDuration(),
      .trace_every_n = 1,
  };

  auto server_or = ClusterNode::Create(server_cfg);
  ASSERT_TRUE(server_or.ok()) << server_or.status();
  auto client_or = ClusterNode::Create(client_cfg);
  ASSERT_TRUE(client_or.ok()) << client_or.status();

  ASSERT_EQ((*server_or)->LocalTargets().size(), 2);
  ASSERT_EQ((*client_or)->LocalTargets().size(), 3);

  (*server_or)->ResetTimer();
  (*client_or)->ResetTimer();

  const NodeMetricsSnapshot client_snap =
      (*client_or)->RunWorkload((*server_or)->LocalTargets(), nullptr);
  EXPECT_EQ(client_snap.transport.write.errors, 0);
  EXPECT_EQ(client_snap.transport.write.e2e_latency_us.Count(), 12);
  EXPECT_EQ(client_snap.transport.write.bytes, 12 * 16);

  const NodeMetricsSnapshot server_snap = (*server_or)->CaptureMetrics();
  EXPECT_EQ(server_snap.transport.rpc_requests_received, 6);

  EXPECT_TRUE((*server_or)->CollectTraces().empty());
  const std::vector<InstanceTrace> traces = (*client_or)->CollectTraces();
  ASSERT_EQ(traces.size(), 3);
  EXPECT_EQ(traces[0].filename, "node_1_inst_0.json");
  EXPECT_THAT(traces[0].json, HasSubstr("TransportImpl::Post"));
}

TEST(ClusterNodeTest, DurationKeepsStreamsRunningUntilDeadline) {
  const absl::Duration duration = absl::Seconds(1);
  NodeConfig server_cfg{
      .ip = "127.0.0.1",
      .num_instances = 1,
      .base_control_port = util::FindFreePort(AF_INET, /*tcp=*/true),
      .workload_generator = std::make_shared<workloads::SerialFixedWrite>(16),
      .metrics_interval = absl::ZeroDuration(),
  };
  NodeConfig client_cfg{
      .ip = "127.0.0.1",
      .num_instances = 2,
      .node_index = 1,
      .base_control_port = util::FindFreePort(AF_INET, /*tcp=*/true),
      .workload_generator = std::make_shared<workloads::SerialFixedWrite>(16),
      .num_xfers = 1,
      .duration = duration,
      .metrics_interval = absl::ZeroDuration(),
  };

  auto server_or = ClusterNode::Create(server_cfg);
  ASSERT_TRUE(server_or.ok()) << server_or.status();
  auto client_or = ClusterNode::Create(client_cfg);
  ASSERT_TRUE(client_or.ok()) << client_or.status();

  const absl::Time start = absl::Now();
  const NodeMetricsSnapshot client_snap =
      (*client_or)->RunWorkload((*server_or)->LocalTargets(), nullptr);

  EXPECT_GE(absl::Now() - start, duration);
  EXPECT_EQ(client_snap.transport.write.errors, 0);
  // Two streams bound by `num_xfers = 1` would stop after 2 transfers.
  EXPECT_GT(client_snap.transport.write.e2e_latency_us.Count(), 2);
}

TEST(ClusterNodeTest, TransferRejectedByTransportIsReportedAsError) {
  NodeConfig client_cfg{
      .ip = "127.0.0.1",
      .num_instances = 1,
      .base_control_port = util::FindFreePort(AF_INET, /*tcp=*/true),
      .workload_generator = std::make_shared<workloads::SerialFixedWrite>(16),
      .num_xfers = 3,
      .metrics_interval = absl::ZeroDuration(),
  };
  auto client_or = ClusterNode::Create(client_cfg);
  ASSERT_TRUE(client_or.ok()) << client_or.status();
  // Post() rejects a peer that is not a valid "<ip>:<port>" endpoint.
  const std::vector<PeerTarget> targets = {PeerTarget{
      .endpoint = "not-an-endpoint",
      .raddr = (*client_or)->LocalTargets()[0].raddr,
  }};

  const NodeMetricsSnapshot snap = (*client_or)->RunWorkload(targets, nullptr);

  // The stream stops at the first rejected transfer.
  EXPECT_EQ(snap.transport.write.errors, 1);
  EXPECT_EQ(snap.transport.write.e2e_latency_us.Count(), 0);
}

}  // namespace
}  // namespace peregrine::cluster
