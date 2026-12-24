"""Bounded reference page-cache model; not a claim about a physical TLB."""
from collections import OrderedDict
import argparse
import json
from pathlib import Path

MAX_REFERENCES=1_000_000


def simulate(trace, sets, ways, policy):
    if (type(sets) is not int or type(ways) is not int or not 1<=sets<=4096
            or not 1<=ways<=4096 or policy not in ("lru","fifo")):
        raise ValueError("invalid reference cache configuration")
    if len(trace)>MAX_REFERENCES:
        raise ValueError("trace exceeds reference budget")
    buckets={}
    misses=0
    for page in trace:
        if type(page) is not int or not 0<=page<2**64:
            raise ValueError("page identity must be an unsigned integer")
        cache=buckets.setdefault(page % sets,OrderedDict())
        if page in cache:
            if policy=="lru":
                cache.move_to_end(page)
            continue
        misses+=1
        cache[page]=None
        if len(cache)>ways:
            cache.popitem(last=False)
    return misses


def compare(trace, sets, ways):
    # Mapped versus fully associative with the same total count. A positive
    # gap describes this abstract modulo mapping, never hardware counters.
    if type(sets) is not int or type(ways) is not int or sets*ways>4096:
        raise ValueError("comparison capacity exceeds supported bound")
    mapped_lru=simulate(trace,sets,ways,"lru")
    return {"model":"abstract-modulo-page-cache","references":len(trace),
            "distinct_pages":len(set(trace)), "sets":sets,"ways":ways,
            "fully_associative_lru":simulate(trace,1,sets*ways,"lru"),
            "mapped_lru":mapped_lru,"mapped_fifo":simulate(trace,sets,ways,"fifo")}


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace",type=Path,help="JSON array of page identities")
    parser.add_argument("--sets",type=int,required=True)
    parser.add_argument("--ways",type=int,required=True)
    args=parser.parse_args()
    if args.trace.stat().st_size>16*1024*1024:
        raise ValueError("trace file exceeds byte budget")
    trace=json.loads(args.trace.read_text(encoding="utf-8"))
    if not isinstance(trace,list):
        raise ValueError("trace must be a JSON array")
    print(json.dumps(compare(trace,args.sets,args.ways),sort_keys=True))
