#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Standalone native benchmark.

Warms up both routes, then reports per-batch retrieval time and peak scratch
memory for the exhaustive reference and the accelerated engine, plus a batch
delist timing and process peak RSS. Writes data/benchmark_report.json.

Run:  python3 -I scripts/benchmark.py [repeats]
"""
from __future__ import annotations

import json
import os
import resource
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from backend.native import NativeStore, ROUTE_ENGINE, ROUTE_REF  # noqa: E402
from backend.schemas import parse_hash64  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main() -> int:
    repeats = int(sys.argv[1]) if len(sys.argv) > 1 else 25
    with open(os.path.join(ROOT, "data", "fixture.json"), encoding="utf-8") as f:
        fixture = json.load(f)
    library = [
        (parse_hash64(r["hash"]), r["manuscript_id"], r["version_id"])
        for r in fixture["library"]
    ]
    queries = [parse_hash64(q["hash"]) for q in fixture["queries"]]
    k = fixture["default_k"]

    with NativeStore(library) as store:
        cpu = store.cpu_features()
        # Warm-up: JIT-independent, but first calls pay page-fault / cache
        # costs; run both routes several times before measuring.
        for _ in range(5):
            store.search(queries, k, ROUTE_REF)
            store.search(queries, k, ROUTE_ENGINE)

        def measure(route: int):
            peak_scratch = 0
            best = float("inf")
            total = 0.0
            for _ in range(repeats):
                t0 = time.perf_counter()
                rows, peak_scratch = store.search(queries, k, route)
                dt = (time.perf_counter() - t0) * 1000.0
                best = min(best, dt)
                total += dt
            return {
                "ms_per_batch_avg": round(total / repeats, 3),
                "ms_per_batch_best": round(best, 3),
                "peak_scratch_kib": round(peak_scratch / 1024, 1),
                "rows_last_run": sum(len(r) for r in rows),
            }

        ref = measure(ROUTE_REF)
        engine = measure(ROUTE_ENGINE)

        # Batch delist timing: 400 distinct (manuscript, version 1) pairs that
        # all exist in the current snapshot.
        targets = [(m, 1) for m in range(2, 402) if store.contains(m, 1)]
        size_before = store.size
        t0 = time.perf_counter()
        size_after = store.delist(targets)
        delist_ms = (time.perf_counter() - t0) * 1000.0

    rss_mib = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024
    report = {
        "fixture": {
            "versions": len(library),
            "queries": len(queries),
            "k": k,
            "seed": fixture["seed"],
        },
        "cpu": cpu,
        "repeats": repeats,
        "route_ref_exhaustive": ref,
        "route_engine_accelerated": engine,
        "speedup_avg": round(ref["ms_per_batch_avg"] /
                             engine["ms_per_batch_avg"], 2),
        "delist": {
            "batch_size": len(targets),
            "elapsed_ms": round(delist_ms, 3),
            "library_size_before": size_before,
            "library_size_after": size_after,
        },
        "process_peak_rss_mib": round(rss_mib, 1),
    }
    out = os.path.join(ROOT, "data", "benchmark_report.json")
    with open(out, "w", encoding="utf-8") as f:
        json.dump(report, f, indent=2)
    print(json.dumps(report, indent=2))
    print(f"\nreport -> {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
