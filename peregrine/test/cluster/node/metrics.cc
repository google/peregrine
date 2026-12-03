#include "peregrine/test/cluster/node/metrics.h"

#include <dirent.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "peregrine/src/api/transport_metrics.h"
#include "peregrine/src/util/thread.h"

namespace peregrine::cluster {
namespace {

void MergeHistogram(Log2Histogram<32>& dst, const Log2Histogram<32>& src) {
  dst.sum += src.sum;
  for (int i = 0; i < dst.NumBuckets(); ++i) {
    dst.buckets[i] += src.buckets[i];
  }
}

void MergeOpMetrics(OpMetrics& dst, const OpMetrics& src) {
  MergeHistogram(dst.e2e_latency_us, src.e2e_latency_us);
  MergeHistogram(dst.request_size_bytes, src.request_size_bytes);
  dst.bytes += src.bytes;
  dst.errors += src.errors;
}

uint64_t CountDirEntries(const char* path) {
  DIR* dir = ::opendir(path);
  if (dir == nullptr) return 0;
  uint64_t count = 0;
  while (struct dirent* entry = ::readdir(dir)) {
    if (std::strcmp(entry->d_name, ".") != 0 &&
        std::strcmp(entry->d_name, "..") != 0) {
      ++count;
    }
  }
  ::closedir(dir);
  return count;
}

}  // namespace

CpuTimer::CpuTimer() { Reset(); }

void CpuTimer::Reset() {
  start_wall_ = absl::Now();
  struct rusage start_rusage{};  // NOLINT(misc-include-cleaner)
  getrusage(RUSAGE_SELF, &start_rusage);
  start_user_cpu_ = absl::DurationFromTimeval(start_rusage.ru_utime);
  start_sys_cpu_ = absl::DurationFromTimeval(start_rusage.ru_stime);
}

CpuStats CpuTimer::Snapshot() const {
  const absl::Time now_wall = absl::Now();
  struct rusage now_rusage{};  // NOLINT(misc-include-cleaner)
  getrusage(RUSAGE_SELF, &now_rusage);

  const absl::Duration user_delta =
      absl::DurationFromTimeval(now_rusage.ru_utime) - start_user_cpu_;
  const absl::Duration sys_delta =
      absl::DurationFromTimeval(now_rusage.ru_stime) - start_sys_cpu_;

  CpuStats stats;
  stats.wall_ms = absl::ToDoubleMilliseconds(
      std::max(absl::ZeroDuration(), now_wall - start_wall_));
  stats.user_cpu_ms = std::max(0.0, absl::ToDoubleMilliseconds(user_delta));
  stats.sys_cpu_ms = std::max(0.0, absl::ToDoubleMilliseconds(sys_delta));
  if (stats.wall_ms > 0.0) {
    stats.avg_cores = (stats.user_cpu_ms + stats.sys_cpu_ms) / stats.wall_ms;
  }
  return stats;
}

ProcessResources CaptureProcessResources() {
  ProcessResources res;
  {
    std::ifstream statm("/proc/self/statm");
    uint64_t size_pages = 0;
    uint64_t rss_pages = 0;
    if (statm >> size_pages >> rss_pages) {
      const int64_t page_size = ::sysconf(_SC_PAGESIZE);
      if (page_size > 0) {
        res.rss_bytes = rss_pages * static_cast<uint64_t>(page_size);
      }
    }
  }

  struct rusage ru{};  // NOLINT(misc-include-cleaner)
  if (getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0) {
    res.peak_rss_bytes = static_cast<uint64_t>(ru.ru_maxrss) * 1024;
  }

  const uint64_t fd_entries = CountDirEntries("/proc/self/fd");
  res.open_fds = fd_entries > 0 ? fd_entries - 1 : 0;
  res.num_threads = CountDirEntries("/proc/self/task");
  return res;
}

void MergeTransportMetrics(TransportMetrics& dst, const TransportMetrics& src) {
  MergeOpMetrics(dst.write, src.write);
  MergeOpMetrics(dst.read, src.read);
  dst.tcp_connect_failures += src.tcp_connect_failures;
  dst.rpc_requests_received += src.rpc_requests_received;
}

ScopedMetricsSampler::ScopedMetricsSampler(absl::Duration interval,
                                           CaptureCallback capture_fn,
                                           SampleCallback on_sample)
    : interval_(interval),
      capture_fn_(std::move(capture_fn)),
      on_sample_(std::move(on_sample)) {
  if (interval_ > absl::ZeroDuration() && capture_fn_ != nullptr &&
      on_sample_ != nullptr) {
    thread_ = util::Thread([this]() {
      while (!stop_.WaitForNotificationWithTimeout(interval_)) {
        on_sample_(capture_fn_());
      }
    });
  }
}

ScopedMetricsSampler::~ScopedMetricsSampler() { Stop(); }

void ScopedMetricsSampler::Stop() {
  if (!stop_.HasBeenNotified()) {
    stop_.Notify();
  }
  if (thread_.joinable()) {
    thread_.join();
  }
}

}  // namespace peregrine::cluster
