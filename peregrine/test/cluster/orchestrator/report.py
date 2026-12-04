"""Multi-node JSON metrics parser and summary report generator."""

from collections.abc import Mapping, Sequence
import dataclasses
import json
import statistics
from typing import Any

NODE_READY_PREFIX = "PEREGRINE_NODE_READY "
METRICS_SAMPLE_PREFIX = "PEREGRINE_METRICS_SAMPLE "
WORKLOAD_DONE_PREFIX = "PEREGRINE_WORKLOAD_DONE "
NODE_DONE_PREFIX = "PEREGRINE_NODE_DONE "


def parse_prefixed_json(line: str, prefix: str) -> dict[str, Any] | None:
  """Extracts and parses the JSON payload if `line` starts with `prefix`."""
  stripped = line.strip()
  if not stripped.startswith(prefix):
    return None
  payload = stripped[len(prefix) :].strip()
  return json.loads(payload)


def _merge_histogram(dst: dict[str, Any], src: Mapping[str, Any]) -> None:
  """Accumulates `src` Log2Histogram counts and sum into `dst`."""
  dst["sum"] = dst.get("sum", 0) + int(src.get("sum", 0))
  dst["count"] = dst.get("count", 0) + int(src.get("count", 0))
  src_buckets = list(src.get("buckets", [0] * 32))
  dst_buckets = dst.setdefault("buckets", [0] * len(src_buckets))
  for i, val in enumerate(src_buckets):
    if i < len(dst_buckets):
      dst_buckets[i] += int(val)


def _merge_op_metrics(dst: dict[str, Any], src: Mapping[str, Any]) -> None:
  """Accumulates `src` operation bytes, errors, and histograms into `dst`."""
  dst["bytes"] = dst.get("bytes", 0) + int(src.get("bytes", 0))
  dst["errors"] = dst.get("errors", 0) + int(src.get("errors", 0))
  _merge_histogram(
      dst.setdefault("e2e_latency_us", {}), src.get("e2e_latency_us", {})
  )
  _merge_histogram(
      dst.setdefault("request_size_bytes", {}),
      src.get("request_size_bytes", {}),
  )


def merge_transport_dicts(
    snapshots: Sequence[Mapping[str, Any]],
) -> dict[str, Any]:
  """Merges the `transport` section across multiple node snapshots."""
  merged: dict[str, Any] = {
      "write": {
          "bytes": 0,
          "errors": 0,
          "e2e_latency_us": {"sum": 0, "count": 0, "buckets": [0] * 32},
          "request_size_bytes": {"sum": 0, "count": 0, "buckets": [0] * 32},
      },
      "read": {
          "bytes": 0,
          "errors": 0,
          "e2e_latency_us": {"sum": 0, "count": 0, "buckets": [0] * 32},
          "request_size_bytes": {"sum": 0, "count": 0, "buckets": [0] * 32},
      },
      "tcp_connect_failures": 0,
      "rpc_requests_received": 0,
  }
  for snap in snapshots:
    t = snap.get("transport", {})
    _merge_op_metrics(merged["write"], t.get("write", {}))
    _merge_op_metrics(merged["read"], t.get("read", {}))
    merged["tcp_connect_failures"] += int(t.get("tcp_connect_failures", 0))
    merged["rpc_requests_received"] += int(t.get("rpc_requests_received", 0))
  return merged


def _percentile_from_log2_histogram_ms(
    hist: Mapping[str, Any], q: float
) -> float:
  """Estimates the q-th quantile (in ms) from a Log2Histogram<32> (in us)."""
  buckets = [int(x) for x in hist.get("buckets", ())]
  total = sum(buckets)
  if total <= 0:
    return 0.0
  target = q * total
  cum = 0
  for i, count in enumerate(buckets):
    if count <= 0:
      continue
    prev_cum = cum
    cum += count
    if cum >= target:
      low_us = 0.0 if i == 0 else float(1 << (i - 1))
      high_us = 1.0 if i == 0 else float(1 << i)
      frac = max(0.0, min(1.0, (target - prev_cum) / count))
      return (low_us + frac * (high_us - low_us)) / 1000.0
  return 0.0


def _summarize_op_latency(op: Mapping[str, Any]) -> dict[str, Any]:
  """Computes count, mean_ms, and percentiles from an OpMetrics dict."""
  hist = op.get("e2e_latency_us", {})
  bucket_sum = sum(int(x) for x in hist.get("buckets", ()))
  count = int(hist.get("count", 0)) or bucket_sum
  if count > 0:
    mean_ms = (float(hist.get("sum", 0)) / count) / 1000.0
    p50_ms = _percentile_from_log2_histogram_ms(hist, 0.50)
    p90_ms = _percentile_from_log2_histogram_ms(hist, 0.90)
    p99_ms = _percentile_from_log2_histogram_ms(hist, 0.99)
    p999_ms = _percentile_from_log2_histogram_ms(hist, 0.999)
  else:
    mean_ms = p50_ms = p90_ms = p99_ms = p999_ms = 0.0
  return {
      "count": count,
      "mean_ms": mean_ms,
      "p50_ms": p50_ms,
      "p90_ms": p90_ms,
      "p99_ms": p99_ms,
      "p999_ms": p999_ms,
  }


def _aggregate_latency(
    active_snaps: Sequence[Mapping[str, Any]],
    sender_transport: Mapping[str, Any],
) -> dict[str, Any]:
  """Computes cluster-wide latency percentiles, elapsed time, and throughput."""
  write_op = sender_transport.get("write", {})
  read_op = sender_transport.get("read", {})
  write_lat = _summarize_op_latency(write_op)
  read_lat = _summarize_op_latency(read_op)

  combined_hist: dict[str, Any] = {"sum": 0, "count": 0, "buckets": [0] * 32}
  _merge_histogram(combined_hist, write_op.get("e2e_latency_us", {}))
  _merge_histogram(combined_hist, read_op.get("e2e_latency_us", {}))
  combined_lat = _summarize_op_latency({"e2e_latency_us": combined_hist})

  total_count = combined_lat["count"]
  total_errors = int(write_op.get("errors", 0)) + int(read_op.get("errors", 0))
  xfer_size_bytes = (
      max(int(s.get("xfer_size_bytes", 0)) for s in active_snaps)
      if active_snaps
      else 0
  )
  elapsed_ms = (
      max(float(s.get("cpu", {}).get("wall_ms", 0.0)) for s in active_snaps)
      if active_snaps
      else 0.0
  )

  transfers_per_sec = (
      (total_count / (elapsed_ms / 1000.0)) if elapsed_ms > 0.0 else 0.0
  )
  total_bytes = int(write_op.get("bytes", 0)) + int(read_op.get("bytes", 0))
  if total_bytes <= 0:
    total_bytes = total_count * xfer_size_bytes
  throughput_gbps = (
      (total_bytes * 8.0) / ((elapsed_ms / 1000.0) * 1e9)
      if elapsed_ms > 0.0
      else 0.0
  )

  return {
      "count": total_count,
      "errors": total_errors,
      "xfer_size_bytes": xfer_size_bytes,
      "p50_ms": combined_lat["p50_ms"],
      "p90_ms": combined_lat["p90_ms"],
      "p99_ms": combined_lat["p99_ms"],
      "p999_ms": combined_lat["p999_ms"],
      "mean_ms": combined_lat["mean_ms"],
      "write": write_lat,
      "read": read_lat,
      "elapsed_ms": elapsed_ms,
      "transfers_per_sec": transfers_per_sec,
      "throughput_gbps": throughput_gbps,
  }


def summarize_node_snapshot(snap: Mapping[str, Any]) -> dict[str, Any]:
  """Computes latency and throughput summary for a single node snapshot."""
  return _aggregate_latency([snap], merge_transport_dicts([snap]))


def aggregate_cluster_results(
    config_summary: Mapping[str, Any],
    sender_workload_snapshots: Sequence[Mapping[str, Any]],
    sender_final_snapshots: Sequence[Mapping[str, Any]],
    receiver_final_snapshots: Sequence[Mapping[str, Any]],
    timing: Mapping[str, float] | None = None,
) -> dict[str, Any]:
  """Aggregates final metrics across all sender (client) and receiver (server) nodes."""
  active_snaps = (
      sender_workload_snapshots
      if sender_workload_snapshots
      else sender_final_snapshots
  )
  sender_transport = merge_transport_dicts(
      sender_final_snapshots or active_snaps
  )

  sender_cpu_cores = sum(
      float(s.get("cpu", {}).get("avg_cores", 0.0)) for s in active_snaps
  )
  receiver_cpu_cores = sum(
      float(s.get("cpu", {}).get("avg_cores", 0.0))
      for s in receiver_final_snapshots
  )

  sender_res_snaps = sender_final_snapshots or active_snaps
  def _max_res(snaps: Sequence[Mapping[str, Any]], key: str) -> int:
    return max((int(s.get("resources", {}).get(key, 0)) for s in snaps),
               default=0)

  resources = {
      "sender_max_rss_bytes": _max_res(sender_res_snaps, "rss_bytes"),
      "receiver_max_rss_bytes": _max_res(receiver_final_snapshots, "rss_bytes"),
      "sender_peak_rss_bytes": _max_res(sender_res_snaps, "peak_rss_bytes"),
      "receiver_peak_rss_bytes": _max_res(
          receiver_final_snapshots, "peak_rss_bytes"
      ),
      "sender_max_open_fds": _max_res(sender_res_snaps, "open_fds"),
      "receiver_max_open_fds": _max_res(receiver_final_snapshots, "open_fds"),
      "sender_max_num_threads": _max_res(sender_res_snaps, "num_threads"),
      "receiver_max_num_threads": _max_res(
          receiver_final_snapshots, "num_threads"
      ),
  }

  result: dict[str, Any] = {
      "config": dict(config_summary),
      "latency": _aggregate_latency(active_snaps, sender_transport),
      "cpu": {
          "sender_total_avg_cores": sender_cpu_cores,
          "receiver_total_avg_cores": receiver_cpu_cores,
      },
      "resources": resources,
      "sender_transport": sender_transport,
      "receiver_transport": merge_transport_dicts(receiver_final_snapshots),
  }
  if timing:
    result["timing"] = {k: float(v) for k, v in timing.items()}
  return result


@dataclasses.dataclass(frozen=True)
class ScaleThresholds:
  """Optional pass/fail bounds for cluster scale and soak test verification."""

  max_errors: int = 0
  max_tcp_connect_failures: int = 0
  min_completed_xfers: int | None = None
  max_init_ms: float | None = None
  max_elapsed_ms: float | None = None
  max_peak_rss_bytes: int | None = None
  max_open_fds: int | None = None
  max_num_threads: int | None = None


def check_cluster_results(
    aggregated: Mapping[str, Any],
    thresholds: ScaleThresholds = ScaleThresholds(),
) -> list[str]:
  """Returns threshold violation messages for `aggregated` (empty = pass)."""
  violations: list[str] = []
  lat = aggregated.get("latency", {})
  st = aggregated.get("sender_transport", {})
  rt = aggregated.get("receiver_transport", {})
  res = aggregated.get("resources", {})
  timing = aggregated.get("timing", {})

  total_errors = int(lat.get("errors", 0))
  rx_errors = int(rt.get("write", {}).get("errors", 0)) + int(
      rt.get("read", {}).get("errors", 0)
  )
  if total_errors > thresholds.max_errors:
    violations.append(
        f"transfer errors={total_errors} exceeds max={thresholds.max_errors}"
    )
  if rx_errors > thresholds.max_errors:
    violations.append(
        f"receiver errors={rx_errors} exceeds max={thresholds.max_errors}"
    )

  tcp_failures = int(st.get("tcp_connect_failures", 0)) + int(
      rt.get("tcp_connect_failures", 0)
  )
  if tcp_failures > thresholds.max_tcp_connect_failures:
    violations.append(
        f"tcp_connect_failures={tcp_failures} exceeds"
        f" max={thresholds.max_tcp_connect_failures}"
    )

  if thresholds.min_completed_xfers is not None:
    completed = int(lat.get("count", 0))
    if completed < thresholds.min_completed_xfers:
      violations.append(
          f"completed xfers={completed} below"
          f" min={thresholds.min_completed_xfers}"
      )

  if thresholds.max_init_ms is not None:
    init_ms = float(timing.get("init_ms", 0.0))
    if init_ms > thresholds.max_init_ms:
      violations.append(
          f"init_ms={init_ms:.1f} exceeds max={thresholds.max_init_ms:.1f}"
      )

  if thresholds.max_elapsed_ms is not None:
    elapsed_ms = float(lat.get("elapsed_ms", 0.0))
    if elapsed_ms > thresholds.max_elapsed_ms:
      violations.append(
          f"elapsed_ms={elapsed_ms:.1f} exceeds"
          f" max={thresholds.max_elapsed_ms:.1f}"
      )

  for role, key_prefix in (("client", "sender"), ("server", "receiver")):
    if thresholds.max_peak_rss_bytes is not None:
      val = int(res.get(f"{key_prefix}_peak_rss_bytes", 0))
      if val > thresholds.max_peak_rss_bytes:
        violations.append(
            f"{role} peak_rss_bytes={val} exceeds"
            f" max={thresholds.max_peak_rss_bytes}"
        )
    if thresholds.max_open_fds is not None:
      val = int(res.get(f"{key_prefix}_max_open_fds", 0))
      if val > thresholds.max_open_fds:
        violations.append(
            f"{role} open_fds={val} exceeds max={thresholds.max_open_fds}"
        )
    if thresholds.max_num_threads is not None:
      val = int(res.get(f"{key_prefix}_max_num_threads", 0))
      if val > thresholds.max_num_threads:
        violations.append(
            f"{role} num_threads={val} exceeds max={thresholds.max_num_threads}"
        )

  return violations


def resource_sample(snap: Mapping[str, Any]) -> dict[str, Any]:
  """Reduces a node metrics snapshot to the fields used to check for growth."""
  res = snap.get("resources", {})
  return {
      "elapsed_ms": float(snap.get("cpu", {}).get("wall_ms", 0.0)),
      "rss_bytes": int(res.get("rss_bytes", 0)),
      "open_fds": int(res.get("open_fds", 0)),
      "num_threads": int(res.get("num_threads", 0)),
  }


@dataclasses.dataclass(frozen=True)
class GrowthThresholds:
  """Per-node limits on resource growth over a run, after a warm-up period.

  Growth is the median of the last quarter of a node's post-warm-up samples
  minus the median of the first quarter. A limit set to None is not checked.
  """

  # Leading share of the run, by elapsed time, that is ignored.
  warmup_fraction: float = 0.25
  # Fewest post-warm-up samples a node needs for its growth to be judged.
  min_samples: int = 8
  # Largest allowed RSS growth, as a fraction of the post-warm-up baseline.
  max_rss_growth_fraction: float | None = 0.10
  max_open_fds_growth: int | None = 16
  max_num_threads_growth: int | None = 16


def _median_growth(
    steady: Sequence[Mapping[str, Any]], key: str
) -> tuple[float, float]:
  """Returns (baseline, growth) of `key` between the first and last quarter."""
  quarter = max(1, len(steady) // 4)
  baseline = statistics.median(s[key] for s in steady[:quarter])
  final = statistics.median(s[key] for s in steady[-quarter:])
  return baseline, final - baseline


def check_resource_growth(
    samples: Mapping[str, Sequence[Mapping[str, Any]]],
    thresholds: GrowthThresholds = GrowthThresholds(),
) -> list[str]:
  """Returns violations for nodes whose resource use grew during the run.

  Args:
    samples: Periodic `resource_sample()` records in time order, keyed by node
      label.
    thresholds: Growth limits to apply to every node.

  Returns:
    One message per violated limit. Missing data is reported as a violation
    too, so that it cannot pass: no nodes at all, a node with too few samples
    to judge, or a node without memory readings.
  """
  if not samples:
    return ["no resource samples were recorded"]
  min_samples = max(1, thresholds.min_samples)
  violations: list[str] = []
  for label, series in samples.items():
    end_ms = max((s["elapsed_ms"] for s in series), default=0.0)
    steady = [
        s
        for s in series
        if s["elapsed_ms"] >= thresholds.warmup_fraction * end_ms
    ]
    if len(steady) < min_samples:
      violations.append(
          f"{label}: {len(steady)} samples after warm-up, need at least"
          f" {min_samples} to check growth"
      )
      continue
    if not all(s["rss_bytes"] > 0 for s in steady):
      violations.append(f"{label}: samples are missing memory readings")
      continue

    if thresholds.max_rss_growth_fraction is not None:
      baseline, grown = _median_growth(steady, "rss_bytes")
      limit = thresholds.max_rss_growth_fraction * baseline
      if grown > limit:
        violations.append(
            f"{label}: rss_bytes grew by {grown:.0f} from {baseline:.0f},"
            f" exceeds max growth={limit:.0f}"
        )
    for key, limit in (
        ("open_fds", thresholds.max_open_fds_growth),
        ("num_threads", thresholds.max_num_threads_growth),
    ):
      if limit is None:
        continue
      baseline, grown = _median_growth(steady, key)
      if grown > limit:
        violations.append(
            f"{label}: {key} grew by {grown:.0f} from {baseline:.0f},"
            f" exceeds max growth={limit}"
        )
  return violations


def format_summary_table(aggregated: Mapping[str, Any]) -> str:
  """Formats the aggregated cluster benchmark results into a readable table."""
  cfg = aggregated.get("config", {})
  lat = aggregated.get("latency", {})
  cpu = aggregated.get("cpu", {})
  st = aggregated.get("sender_transport", {})
  rt = aggregated.get("receiver_transport", {})
  write_lat = lat.get("write", _summarize_op_latency(st.get("write", {})))
  read_lat = lat.get("read", _summarize_op_latency(st.get("read", {})))

  lines = [
      "=" * 76,
      "Peregrine Cluster Bipartite Benchmark Results",
      "=" * 76,
      (
          f"Topology          : N={cfg.get('num_client_nodes', 1)} client"
          f" node(s) x N_p={cfg.get('clients_per_node', 1)} instances ->"
          f" M={cfg.get('num_server_nodes', 1)} server node(s) x"
          f" M_p={cfg.get('servers_per_node', 1)} instances"
      ),
      (
          "Traffic / Workload:"
          f" pattern={cfg.get('traffic_pattern', 'all_to_all')},"
          f" workload={cfg.get('workload', 'serial_fixed_write')},"
          f" conn={cfg.get('conn', 1)}, num_xfers={cfg.get('num_xfers', 1)}"
      ),
      f"Transfer Size     : {lat.get('xfer_size_bytes', 0)} B",
      "-" * 76,
      (
          f"Completed Xfers   : {lat.get('count', 0)}"
          f" (errors: {lat.get('errors', 0)})"
      ),
      f"Elapsed Time      : {lat.get('elapsed_ms', 0.0):.3f} ms",
      f"Transfer Rate     : {lat.get('transfers_per_sec', 0.0):.2f} xfers/s",
      f"Throughput        : {lat.get('throughput_gbps', 0.0):.4f} Gbps",
  ]
  timing = aggregated.get("timing", {})
  if "init_ms" in timing:
    lines.append(f"Init Time         : {float(timing['init_ms']):.1f} ms")
  lines.extend([
      "-" * 76,
      "End-to-End Post() Completion Latency (ms):",
      (
          f"  Write: Count {write_lat.get('count', 0)},"
          f" Mean {write_lat.get('mean_ms', 0.0):.3f} ms"
      ),
      (
          "  p50/90/99/99.9 :"
          f" {write_lat.get('p50_ms', 0.0):.3f}/{write_lat.get('p90_ms', 0.0):.3f}/"
          f"{write_lat.get('p99_ms', 0.0):.3f}/{write_lat.get('p999_ms', 0.0):.3f}"
          " ms"
      ),
      (
          f"  Read: Count {read_lat.get('count', 0)},"
          f" Mean {read_lat.get('mean_ms', 0.0):.3f} ms"
      ),
      (
          "  p50/90/99/99.9 :"
          f" {read_lat.get('p50_ms', 0.0):.3f}/{read_lat.get('p90_ms', 0.0):.3f}/"
          f"{read_lat.get('p99_ms', 0.0):.3f}/{read_lat.get('p999_ms', 0.0):.3f}"
          " ms"
      ),
      "-" * 76,
      "Transport & CPU Telemetry:",
      (
          "  Client Write    :"
          f" {st.get('write', {}).get('bytes', 0)} B,"
          f" errors={st.get('write', {}).get('errors', 0)},"
          f" tcp_connect_failures={st.get('tcp_connect_failures', 0)}"
      ),
  ])
  read_bytes = int(st.get("read", {}).get("bytes", 0))
  read_errors = int(st.get("read", {}).get("errors", 0))
  if read_bytes > 0 or read_errors > 0:
    lines.append(f"  Client Read     : {read_bytes} B, errors={read_errors}")
  lines.extend([
      (
          "  Server RPCs     :"
          f" rpc_requests_received={rt.get('rpc_requests_received', 0)},"
          f" tcp_connect_failures={rt.get('tcp_connect_failures', 0)}"
      ),
      (
          "  Avg CPU Cores   :"
          f" clients={cpu.get('sender_total_avg_cores', 0.0):.2f} cores,"
          f" servers={cpu.get('receiver_total_avg_cores', 0.0):.2f} cores"
      ),
  ])
  res = aggregated.get("resources", {})
  if any(int(v) > 0 for v in res.values()):
    mib = 1024 * 1024
    s_rss = int(res.get("sender_max_rss_bytes", 0)) / mib
    s_peak = int(res.get("sender_peak_rss_bytes", 0)) / mib
    r_rss = int(res.get("receiver_max_rss_bytes", 0)) / mib
    r_peak = int(res.get("receiver_peak_rss_bytes", 0)) / mib
    lines.append(
        "  Final Resources :"
        f" clients={s_rss:.1f} MiB (peak {s_peak:.1f} MiB,"
        f" {int(res.get('sender_max_open_fds', 0))} fds,"
        f" {int(res.get('sender_max_num_threads', 0))} threads),"
        f" servers={r_rss:.1f} MiB (peak {r_peak:.1f} MiB,"
        f" {int(res.get('receiver_max_open_fds', 0))} fds,"
        f" {int(res.get('receiver_max_num_threads', 0))} threads)"
    )
  lines.append("=" * 76)
  return "\n".join(lines)
