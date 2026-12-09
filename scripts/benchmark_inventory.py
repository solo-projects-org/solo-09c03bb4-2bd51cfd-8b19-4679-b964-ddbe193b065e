#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Inventory benchmark and acceptance-budget check.

Acceptance targets (200,000 in-library versions, max_distance=2, same machine,
after warm-up):
  * median inventory request time <= 30x the median time of a 32-image
    /search request on the exhaustive `ref` route;
  * grouping index + working memory (native scratch high-water) <= 64 MiB.

Two libraries are measured:
  * the fixed-seed stock fixture (the acceptance workload);
  * a synthetic dense shared-image library of ~200k versions that produces
    hundreds of thousands of cross-manuscript edges, to prove the memory
    budget holds under a worst-case grouping load rather than the sparse
    stock graph.

Writes data/inventory_benchmark_report.json.
Run:  python3 -I scripts/benchmark_inventory.py [repeats]
"""
from __future__ import annotations

import json
import os
import random
import resource
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from backend.native import NativeStore, ROUTE_REF  # noqa: E402
from backend.schemas import parse_hash64  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUDGET_RATIO = 30.0
BUDGET_SCRATCH_MIB = 64.0


def median(xs):
    xs = sorted(xs)
    mid = len(xs) // 2
    return xs[mid] if len(xs) % 2 else (xs[mid - 1] + xs[mid]) / 2.0


def time_ref_median(store, queries, k, repeats):
    for _ in range(5):
        store.search(queries, k, ROUTE_REF)
    ts = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        store.search(queries, k, ROUTE_REF)
        ts.append((time.perf_counter() - t0) * 1000.0)
    return median(ts)


def time_inventory(store, cap, repeats):
    for _ in range(5):
        store.inventory(cap)
    ts = []
    last = None
    for _ in range(repeats):
        t0 = time.perf_counter()
        last = store.inventory(cap)
        ts.append((time.perf_counter() - t0) * 1000.0)
    groups, nodes, edges, peak = last
    return {
        "median_ms": round(median(ts), 3),
        "group_count": len(groups),
        "node_count": nodes,
        "edge_count": edges,
        "peak_scratch_mib": round(peak / 1024 / 1024, 3),
    }


def dense_library(rng, target_versions=200_000):
    """~200k versions arranged into large shared-image clusters to maximize
    cross-manuscript edges (worst case for grouping memory)."""
    lib = []
    manuscript_id = 1
    seeds = [rng.getrandbits(64) for _ in range(4000)]
    si = 0
    while len(lib) < target_versions - 12_000:
        seed = seeds[si % len(seeds)]
        si += 1
        for _ in range(rng.randint(8, 16)):
            h = seed
            for _ in range(rng.randint(0, 2)):
                h ^= 1 << rng.randrange(64)
            for v in range(1, rng.randint(2, 5) + 1):
                lib.append((h, manuscript_id, v))
            manuscript_id += 1
    while len(lib) < target_versions:
        base = rng.getrandbits(64)
        for v in range(1, 6):
            lib.append((base, manuscript_id, v))
        manuscript_id += 1
    return lib


def main() -> int:
    repeats = int(sys.argv[1]) if len(sys.argv) > 1 else 21
    with open(os.path.join(ROOT, "data", "fixture.json"), encoding="utf-8") as f:
        fixture = json.load(f)
    stock = [
        (parse_hash64(r["hash"]), r["manuscript_id"], r["version_id"])
        for r in fixture["library"]
    ]
    queries = [parse_hash64(q["hash"]) for q in fixture["queries"]]
    k = fixture["default_k"]

    report = {"repeats": repeats, "budgets": {
        "max_median_ratio_vs_ref_search": BUDGET_RATIO,
        "max_scratch_mib": BUDGET_SCRATCH_MIB,
    }}

    print("== stock fixture (acceptance workload) ==")
    with NativeStore(stock) as store:
        ref_ms = time_ref_median(store, queries, k, repeats)
        print(f"ref /search (32 images) median: {ref_ms:.2f} ms")
        stock_runs = {}
        for cap in (0, 1, 2):
            r = time_inventory(store, cap, repeats)
            r["ratio_vs_ref_search"] = round(r["median_ms"] / ref_ms, 3)
            stock_runs[f"max_distance_{cap}"] = r
            print(f"inventory cap={cap}: {r['median_ms']:.2f} ms "
                  f"({r['ratio_vs_ref_search']:.2f}x ref), "
                  f"groups={r['group_count']} edges={r['edge_count']}, "
                  f"scratch={r['peak_scratch_mib']} MiB")
    report["stock_fixture"] = {
        "versions": len(stock),
        "ref_search_32img_median_ms": round(ref_ms, 3),
        "runs": stock_runs,
    }

    print("== dense worst-case shared-image library ==")
    dense = dense_library(random.Random(20261209))
    with NativeStore(dense) as store:
        dense_runs = {}
        for cap in (0, 1, 2):
            r = time_inventory(store, cap, repeats)
            dense_runs[f"max_distance_{cap}"] = r
            print(f"inventory cap={cap}: {r['median_ms']:.2f} ms, "
                  f"groups={r['group_count']} edges={r['edge_count']}, "
                  f"scratch={r['peak_scratch_mib']} MiB")
    report["dense_worst_case"] = {
        "versions": len(dense),
        "runs": dense_runs,
    }
    report["process_peak_rss_mib"] = round(
        resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024, 1)

    # Acceptance verdict on the required workload (stock, cap=2).
    cap2 = stock_runs["max_distance_2"]
    ratio_ok = cap2["ratio_vs_ref_search"] <= BUDGET_RATIO
    mem_ok = cap2["peak_scratch_mib"] <= BUDGET_SCRATCH_MIB
    dense_mem_ok = all(
        r["peak_scratch_mib"] <= BUDGET_SCRATCH_MIB
        for r in dense_runs.values())
    report["acceptance"] = {
        "median_ratio": cap2["ratio_vs_ref_search"],
        "median_ratio_ok": ratio_ok,
        "stock_scratch_mib": cap2["peak_scratch_mib"],
        "stock_scratch_ok": mem_ok,
        "dense_scratch_ok": dense_mem_ok,
        "passed": ratio_ok and mem_ok and dense_mem_ok,
    }
    print("\nacceptance:", json.dumps(report["acceptance"], indent=2))

    out = os.path.join(ROOT, "data", "inventory_benchmark_report.json")
    with open(out, "w", encoding="utf-8") as f:
        json.dump(report, f, indent=2)
    print(f"report -> {out}")
    return 0 if report["acceptance"]["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
