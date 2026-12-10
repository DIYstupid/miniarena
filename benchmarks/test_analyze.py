import unittest
from analyze import percentile, distribution, analyze
import tempfile
from pathlib import Path
import json
class AnalysisTests(unittest.TestCase):
    def test_nearest_rank_is_sorted(self):
        self.assertEqual(percentile([100, 1, 3, 2], .5), 2)
        self.assertEqual(percentile([100, 1, 3, 2], .99), 100)
        self.assertIsNone(percentile([], .99))
    def test_units_are_not_rescaled(self):
        self.assertEqual(distribution([50000, 51000])["p99"], 51000)
class EvidenceTests(unittest.TestCase):
    def test_cpu_quantization_and_command_accounting(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            meta = {"name":"fixture", "scenario":"idle", "bots":1, "bot_start_unix":0, "bot_end_unix":10, "warmup_seconds":0, "sql":{"rows":0,"total_games":0,"wins":0,"npc_rows":0}, "budgets":{"tick_compute_p99_us":25000,"tick_interval_p99_us":60000,"command_p99_ms":150}}
            robot = {"counters":{"login_ok":1,"commands_written":2,"commands_observed":1,"commands_censored_shutdown":1,"battle_slots_offered":3,"commands_attempted":2,"scheduler_slots_missed":1},"latencies":{},"elapsed_seconds":1}
            (root/"case.json").write_text(json.dumps(meta))
            (root/"robot.json").write_text(json.dumps(robot))
            for worker in range(2):
                (root/f"worker-{worker}.csv").write_text("unix_us,compute_us,interval_us,lateness_us,rooms,queued,humans,npcs\n1000000,5,50000,0,0,0,0,0\n")
            (root/"resources.csv").write_text("role,unix_s,cpu_s,rss_bytes,fds\nserver,0,0,1048576,4\nserver,0.001,0.01,1048576,4\nserver,0.501,0.02,1048576,4\n")
            result=analyze(root)
            self.assertTrue(result["passed"], result["failures"])
            self.assertAlmostEqual(result["resources"]["server"]["cpu_percent_one_core"]["max"],2)
            robot["counters"]["commands_written"] = 3
            (root/"robot.json").write_text(json.dumps(robot))
            self.assertIn("command_accounting",analyze(root)["failures"])
    def test_missing_samples_are_not_zero(self):
        self.assertIsNone(distribution([])["p99"])
if __name__ == "__main__": unittest.main()
