"""Independent small reference cache controls, not hardware TLB measurements."""
from pathlib import Path
import random
import sys
import unittest

sys.path.insert(0,str(Path(__file__).resolve().parents[2]/"tools"))
from page_locality import simulate, compare


def oracle(trace, sets, ways, policy):
    resident={}
    missed=0
    for i,page in enumerate(trace):
        group=page % sets
        bucket=resident.setdefault(group,{})
        if page in bucket:
            if policy=="lru":
                bucket[page]=i
        else:
            missed+=1
            if len(bucket)==ways:
                del bucket[min(bucket,key=bucket.get)]
            bucket[page]=i
    return missed


class LocalityModelTests(unittest.TestCase):
    def test_capacity_and_set_conflict_controls(self):
        trace=[1,2,3,4,1,2,5,1,2,3,4,5]
        self.assertEqual(simulate(trace,1,3,"fifo"),9)
        self.assertEqual(simulate(trace,1,4,"fifo"),10)
        self.assertEqual(simulate(trace,1,3,"lru"),10)
        self.assertEqual(simulate(trace,1,4,"lru"),8)
        cyclic=[0,4,8,12]*10
        self.assertEqual(simulate(cyclic,4,1,"lru"),40)
        self.assertEqual(simulate([0,1,2,3]*10,4,1,"lru"),4)

    def test_seeded_models_and_no_false_conflict_claim(self):
        rng=random.Random(42)
        for _ in range(30):
            trace=[rng.randrange(10) for _ in range(40)]
            for sets,ways in [(1,2),(2,2),(4,2)]:
                for policy in ["lru","fifo"]:
                    self.assertEqual(simulate(trace,sets,ways,policy),
                                     oracle(trace,sets,ways,policy))
        x=compare([0,4,8,12]*10,4,1)
        self.assertEqual(x["fully_associative_lru"],4)
        self.assertEqual(x["mapped_lru"],40)
        self.assertEqual(x["mapped_fifo"],40)
        self.assertEqual(x["distinct_pages"],4)

    def test_invalid_configuration(self):
        for args in [([1],0,1,"lru"),([1],1,0,"lru"),([1],1,1,"bogus"),
                     ([-1],1,1,"lru"),([True],1,1,"lru")]:
            with self.assertRaises(ValueError):
                simulate(*args)
