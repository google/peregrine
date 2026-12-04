"""Unit tests for report.py."""

from absl.testing import absltest
from peregrine.test.cluster.orchestrator import report


class ReportTest(absltest.TestCase):

  def test_parse_prefixed_json(self):
    line = 'PEREGRINE_NODE_READY {"targets":["127.0.0.1:10000@12345"]}\n'
    parsed = report.parse_prefixed_json(line, report.NODE_READY_PREFIX)
    self.assertIsNotNone(parsed)
    self.assertEqual(parsed["targets"], ["127.0.0.1:10000@12345"])
    self.assertIsNone(
        report.parse_prefixed_json(line, report.WORKLOAD_DONE_PREFIX)
    )

  def test_aggregate_and_format_summary_table(self):
    buckets = [0] * 32
    buckets[14] = 1000  # [8192, 16384) us
    sender_snap = {
        "num_instances": 1000,
        "xfer_size_bytes": 1,
        "cpu": {
            "wall_ms": 40.0,
            "user_cpu_ms": 80.0,
            "sys_cpu_ms": 40.0,
            "avg_cores": 3.0,
        },
        "resources": {
            "rss_bytes": 64 * 1024 * 1024,
            "peak_rss_bytes": 80 * 1024 * 1024,
            "open_fds": 120,
            "num_threads": 16,
        },
        "transport": {
            "write": {
                "bytes": 1000,
                "errors": 0,
                "e2e_latency_us": {
                    "sum": 16500000,
                    "count": 1000,
                    "buckets": buckets,
                },
                "request_size_bytes": {
                    "sum": 1000,
                    "count": 1000,
                    "buckets": [0] * 32,
                },
            },
            "read": {
                "bytes": 0,
                "errors": 0,
                "e2e_latency_us": {"sum": 0, "count": 0, "buckets": [0] * 32},
                "request_size_bytes": {
                    "sum": 0,
                    "count": 0,
                    "buckets": [0] * 32,
                },
            },
            "tcp_connect_failures": 0,
            "rpc_requests_received": 0,
        },
    }
    receiver_snap = {
        "num_instances": 1,
        "xfer_size_bytes": 1,
        "cpu": {
            "wall_ms": 45.0,
            "user_cpu_ms": 10.0,
            "sys_cpu_ms": 20.0,
            "avg_cores": 0.67,
        },
        "resources": {
            "rss_bytes": 32 * 1024 * 1024,
            "peak_rss_bytes": 48 * 1024 * 1024,
            "open_fds": 45,
            "num_threads": 8,
        },
        "transport": {
            "write": {"bytes": 0, "errors": 0},
            "read": {"bytes": 0, "errors": 0},
            "tcp_connect_failures": 0,
            "rpc_requests_received": 1000,
        },
    }
    agg = report.aggregate_cluster_results(
        config_summary={
            "num_client_nodes": 1,
            "clients_per_node": 1000,
            "num_server_nodes": 1,
            "servers_per_node": 1,
            "traffic_pattern": "all_to_all",
            "workload": "serial_fixed_write",
            "conn": 1,
            "num_xfers": 1,
        },
        sender_workload_snapshots=[sender_snap],
        sender_final_snapshots=[sender_snap],
        receiver_final_snapshots=[receiver_snap],
    )
    self.assertEqual(agg["latency"]["count"], 1000)
    self.assertAlmostEqual(agg["latency"]["mean_ms"], 16.5)
    self.assertAlmostEqual(agg["latency"]["p50_ms"], 12.288)
    self.assertEqual(agg["receiver_transport"]["rpc_requests_received"], 1000)
    self.assertEqual(agg["resources"]["sender_max_rss_bytes"], 64 * 1024 * 1024)
    self.assertEqual(
        agg["resources"]["receiver_max_rss_bytes"], 32 * 1024 * 1024
    )
    self.assertEqual(
        agg["resources"]["sender_peak_rss_bytes"], 80 * 1024 * 1024
    )
    self.assertEqual(
        agg["resources"]["receiver_peak_rss_bytes"], 48 * 1024 * 1024
    )
    self.assertEqual(agg["resources"]["sender_max_open_fds"], 120)
    self.assertEqual(agg["resources"]["receiver_max_open_fds"], 45)
    self.assertEqual(agg["resources"]["sender_max_num_threads"], 16)
    self.assertEqual(agg["resources"]["receiver_max_num_threads"], 8)
    table = report.format_summary_table(agg)
    self.assertIn("Completed Xfers   : 1000 (errors: 0)", table)
    self.assertIn("Elapsed Time      : 40.000 ms", table)
    self.assertIn("  Write: Count 1000, Mean 16.500 ms", table)
    self.assertIn("  p50/90/99/99.9 : 12.288/15.565/16.302/16.376 ms", table)
    self.assertIn("  Read: Count 0, Mean 0.000 ms", table)
    self.assertIn("  p50/90/99/99.9 : 0.000/0.000/0.000/0.000 ms", table)
    self.assertIn("rpc_requests_received=1000", table)
    self.assertIn(
        "Final Resources : clients=64.0 MiB (peak 80.0 MiB, 120 fds, 16"
        " threads), servers=32.0 MiB (peak 48.0 MiB, 45 fds, 8 threads)",
        table,
    )

  def test_format_summary_table_omits_resources_when_absent(self):
    agg = report.aggregate_cluster_results(
        config_summary={"num_client_nodes": 1, "num_server_nodes": 1},
        sender_workload_snapshots=[{"cpu": {"wall_ms": 10.0}}],
        sender_final_snapshots=[{"cpu": {"wall_ms": 10.0}}],
        receiver_final_snapshots=[{"cpu": {"wall_ms": 10.0}}],
    )
    self.assertEqual(agg["resources"]["sender_max_rss_bytes"], 0)
    self.assertEqual(agg["resources"]["receiver_max_open_fds"], 0)
    self.assertNotIn("Final Resources", report.format_summary_table(agg))
    self.assertNotIn("Init Time", report.format_summary_table(agg))

  def test_resource_sample_keeps_growth_fields(self):
    sample = report.resource_sample({
        "cpu": {"wall_ms": 1500.0, "avg_cores": 0.5},
        "resources": {
            "rss_bytes": 100,
            "peak_rss_bytes": 200,
            "open_fds": 7,
            "num_threads": 3,
        },
    })

    self.assertEqual(
        sample,
        {
            "elapsed_ms": 1500.0,
            "rss_bytes": 100,
            "open_fds": 7,
            "num_threads": 3,
        },
    )

  def test_check_resource_growth_passes_when_flat_after_warmup(self):
    # RSS climbs during the first quarter of the run and is flat afterwards.
    series = [
        {
            "elapsed_ms": 1000.0 * i,
            "rss_bytes": 100 + 10 * min(i, 10),
            "open_fds": 50,
            "num_threads": 20,
        }
        for i in range(41)
    ]

    self.assertEmpty(report.check_resource_growth({"client-0": series}))

  def test_check_resource_growth_reports_each_growing_resource(self):
    series = [
        {
            "elapsed_ms": 1000.0 * i,
            "rss_bytes": 1000 + 10 * i,
            "open_fds": 50 + i,
            "num_threads": 20 + i,
        }
        for i in range(41)
    ]

    violations = report.check_resource_growth(
        {"server-0": series},
        report.GrowthThresholds(
            max_rss_growth_fraction=0.10,
            max_open_fds_growth=16,
            max_num_threads_growth=16,
        ),
    )

    # After the 10s warm-up, the medians compared are samples 13 and 37.
    self.assertEqual(
        violations,
        [
            "server-0: rss_bytes grew by 240 from 1130, exceeds max growth=113",
            "server-0: open_fds grew by 24 from 63, exceeds max growth=16",
            "server-0: num_threads grew by 24 from 33, exceeds max growth=16",
        ],
    )

  def test_check_resource_growth_skips_limits_set_to_none(self):
    series = [
        {
            "elapsed_ms": 1000.0 * i,
            "rss_bytes": 1000 * (i + 1),
            "open_fds": 50 + 10 * i,
            "num_threads": 20 + 10 * i,
        }
        for i in range(41)
    ]

    self.assertEmpty(
        report.check_resource_growth(
            {"client-0": series},
            report.GrowthThresholds(
                max_rss_growth_fraction=None,
                max_open_fds_growth=None,
                max_num_threads_growth=None,
            ),
        )
    )

  def test_check_resource_growth_rejects_too_few_samples(self):
    series = [
        {
            "elapsed_ms": 1000.0 * i,
            "rss_bytes": 1,
            "open_fds": 1,
            "num_threads": 1,
        }
        for i in range(4)
    ]

    self.assertEqual(
        report.check_resource_growth({"client-0": series, "server-0": []}),
        [
            (
                "client-0: 3 samples after warm-up, need at least 8 to check"
                " growth"
            ),
            (
                "server-0: 0 samples after warm-up, need at least 8 to check"
                " growth"
            ),
        ],
    )

  def test_check_resource_growth_rejects_missing_data(self):
    no_memory = [
        {
            "elapsed_ms": 1000.0 * i,
            "rss_bytes": 0,
            "open_fds": 0,
            "num_threads": 0,
        }
        for i in range(41)
    ]

    self.assertEqual(
        report.check_resource_growth({}),
        ["no resource samples were recorded"],
    )
    self.assertEqual(
        report.check_resource_growth({"server-0": no_memory}),
        ["server-0: samples are missing memory readings"],
    )
    self.assertEqual(
        report.check_resource_growth(
            {"server-0": []}, report.GrowthThresholds(min_samples=0)
        ),
        ["server-0: 0 samples after warm-up, need at least 1 to check growth"],
    )

  def test_timing_and_check_cluster_results(self):
    agg = report.aggregate_cluster_results(
        config_summary={"num_client_nodes": 1, "num_server_nodes": 1},
        sender_workload_snapshots=[{
            "cpu": {"wall_ms": 40.0},
            "transport": {
                "write": {
                    "bytes": 100,
                    "errors": 0,
                    "e2e_latency_us": {"sum": 1000, "count": 10},
                },
                "read": {"bytes": 0, "errors": 0},
                "tcp_connect_failures": 0,
            },
        }],
        sender_final_snapshots=[{
            "resources": {
                "rss_bytes": 50,
                "peak_rss_bytes": 100,
                "open_fds": 20,
                "num_threads": 4,
            },
            "transport": {
                "write": {
                    "bytes": 100,
                    "errors": 0,
                    "e2e_latency_us": {"sum": 1000, "count": 10},
                },
                "read": {"bytes": 0, "errors": 0},
                "tcp_connect_failures": 0,
            },
        }],
        receiver_final_snapshots=[{
            "resources": {
                "rss_bytes": 40,
                "peak_rss_bytes": 80,
                "open_fds": 15,
                "num_threads": 3,
            },
            "transport": {
                "write": {"bytes": 0, "errors": 0},
                "read": {"bytes": 0, "errors": 0},
                "tcp_connect_failures": 0,
            },
        }],
        timing={"init_ms": 120.5},
    )
    self.assertIn(
        "Init Time         : 120.5 ms",
        report.format_summary_table(agg),
    )

    # All bounds satisfied.
    self.assertEqual(
        report.check_cluster_results(
            agg,
            report.ScaleThresholds(
                min_completed_xfers=10,
                max_init_ms=200.0,
                max_elapsed_ms=100.0,
                max_peak_rss_bytes=200,
                max_open_fds=30,
                max_num_threads=8,
            ),
        ),
        [],
    )

    # Violate every bound.
    agg["latency"]["errors"] = 1
    agg["sender_transport"]["tcp_connect_failures"] = 2
    violations = report.check_cluster_results(
        agg,
        report.ScaleThresholds(
            min_completed_xfers=20,
            max_init_ms=50.0,
            max_elapsed_ms=10.0,
            max_peak_rss_bytes=90,
            max_open_fds=18,
            max_num_threads=3,
        ),
    )
    joined = "\n".join(violations)
    self.assertIn("transfer errors=1", joined)
    self.assertIn("tcp_connect_failures=2", joined)
    self.assertIn("completed xfers=10", joined)
    self.assertIn("init_ms=120.5", joined)
    self.assertIn("elapsed_ms=40.0", joined)
    self.assertIn("client peak_rss_bytes=100", joined)
    self.assertIn("client open_fds=20", joined)
    self.assertIn("client num_threads=4", joined)


if __name__ == "__main__":
  absltest.main()
