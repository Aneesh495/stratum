"""Synthetic order-statistic controls; not kernel timing results."""
import sys
from pathlib import Path
import unittest
sys.path.insert(0,str(Path(__file__).resolve().parents[2]/"scripts"))
from compare_benchmarks import summary

class TailSupport(unittest.TestCase):
    def test_identical_centre_different_tail(self):
        a=summary([1]*30)
        b=summary([1]*29+[100])
        self.assertEqual((a["median"],a["q1"],a["q3"]),(b["median"],b["q1"],b["q3"]))
        self.assertEqual(a["max"],1)
        self.assertEqual(b["max"],100)
        self.assertAlmostEqual(a["iid_max_coverage"]["p99"],1-.99**30)
        self.assertFalse(a["iid_max_covers_p99_at_95pct"])
    def test_sample_budget_boundary(self):
        self.assertFalse(summary([1]*298)["iid_max_covers_p99_at_95pct"])
        self.assertTrue(summary([1]*299)["iid_max_covers_p99_at_95pct"])
        self.assertAlmostEqual(summary([1]*3)["iid_max_coverage"]["p95"],1-.95**3)
