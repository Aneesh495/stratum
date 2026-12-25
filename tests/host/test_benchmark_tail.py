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

    def test_overlay_accepts_identical_tracked_input_and_partial_change(self):
        import subprocess
        import tempfile
        from compare_benchmarks import apply_overlay
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp)/"current";source=Path(tmp)/"baseline"
            root.mkdir();source.mkdir()
            def git(*args):
                subprocess.run(["git","-C",str(source),*args],check=True,capture_output=True)
            git("init","-q")
            for name in ("workload.c","driver.py"):
                (source/name).write_text("baseline\n")
                (root/name).write_text("baseline\n")
            git("add",".")
            git("-c","user.name=Test","-c","user.email=test@example.invalid","commit","-qm","fixture")
            self.assertEqual(apply_overlay(root,source,("workload.c","driver.py")),set())
            (root/"driver.py").write_text("updated\n")
            self.assertEqual(apply_overlay(root,source,("workload.c","driver.py")),{"driver.py"})
            self.assertEqual((source/"driver.py").read_text(),"updated\n")
            (source/"workload.c").write_text("unexpected\n")
            with self.assertRaises(RuntimeError):
                apply_overlay(root,source,("workload.c","driver.py"))
