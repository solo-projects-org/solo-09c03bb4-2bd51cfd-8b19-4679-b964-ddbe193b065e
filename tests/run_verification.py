#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end verification and benchmark for the phash service logic.

Checks (all required to pass):
  1. both native routes equal the fixture's independent pure-Python exhaustive
     reference before any delist;
  2. per-image mixed k and explicit tie ordering (version id within a
     manuscript, manuscript id across groups);
  3. delist all-or-nothing: an unknown version id rejects the whole batch and
     leaves the library untouched;
  4. snapshot isolation: a batch pinned at start keeps the old in-library list
     even when a delist happens concurrently;
  5. after a valid delist both routes equal a freshly recomputed Python
     exhaustive reference over the reduced library;
  6. warm-up, then native timings for both routes, peak scratch (from the C++
     metrics) and process peak RSS, plus batch-delist timing.

Run:  python3 -I tests/run_verification.py
"""
from __future__ import annotations

import json
import os
import resource
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from backend.native import (NativeStore, ROUTE_ENGINE, ROUTE_REF,  # noqa: E402
                            UnknownVersionError)
from backend.schemas import parse_hash64  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIXTURE = os.path.join(ROOT, "data", "fixture.json")

failures: list[str] = []


def check(cond: bool, msg: str) -> None:
    print(("  ok   " if cond else "  FAIL ") + msg)
    if not cond:
        failures.append(msg)


def tuplify(candidates):
    return [(c["manuscript_id"], c["version_id"], c["distance"])
            for c in candidates]


def python_reference(library, query_hash, k):
    best: dict[int, tuple[int, int]] = {}
    for h, m, v in library:
        d = bin((query_hash ^ h) & ((1 << 64) - 1)).count("1")
        cur = best.get(m)
        if cur is None or d < cur[1] or (d == cur[1] and v < cur[0]):
            best[m] = (v, d)
    groups = [(m, vd[0], vd[1]) for m, vd in best.items()]
    groups.sort(key=lambda c: (c[2], c[0]))
    return groups[:k]


def main() -> int:
    with open(FIXTURE, encoding="utf-8") as f:
        fixture = json.load(f)
    library = [
        (parse_hash64(row["hash"]), row["manuscript_id"], row["version_id"])
        for row in fixture["library"]
    ]
    queries = [parse_hash64(q["hash"]) for q in fixture["queries"]]
    default_k = fixture["default_k"]
    py_ref = [tuplify(row) for row in fixture["python_reference"]]
    print(f"loaded fixture: {len(library)} versions, {len(queries)} queries, "
          f"seed={fixture['seed']}")

    with NativeStore(library) as store:
        print("cpu:", store.cpu_features())
        check(store.size == len(library), "initial library size")

        # --- 1. both routes vs Python reference (uniform k) ---------------
        print("[1] native routes vs pure-Python exhaustive reference")
        ref_rows, ref_peak = store.search(queries, default_k, ROUTE_REF)
        eng_rows, eng_peak = store.search(queries, default_k, ROUTE_ENGINE)
        check([[(c.manuscript_id, c.version_id, c.distance) for c in row]
               for row in ref_rows] == py_ref,
              "ref route equals Python reference on all 32 queries")
        check([[(c.manuscript_id, c.version_id, c.distance) for c in row]
               for row in eng_rows] == py_ref,
              "engine route equals Python reference on all 32 queries")
        check(ref_rows == eng_rows, "ref and engine routes identical")

        # --- 2. mixed k and tie ordering ----------------------------------
        print("[2] mixed k and tie ordering")
        ks = [default_k] * len(queries)
        ks[0], ks[1], ks[2] = 1, 3, 10
        # Baseline with the largest requested k so every row has its full set.
        baseline, _ = store.search(queries, max(ks), ROUTE_REF)
        rows_by_k = {}
        for k in sorted(set(ks)):
            idxs = [i for i, kk in enumerate(ks) if kk == k]
            rows, _ = store.search([queries[i] for i in idxs], k, ROUTE_ENGINE)
            for local, gi in enumerate(idxs):
                rows_by_k[gi] = rows[local]
        ok_mixed = all(
            len(rows_by_k[i]) == min(ks[i], len(baseline[i]))
            and [(c.manuscript_id, c.version_id, c.distance)
                 for c in rows_by_k[i]] ==
                [(c.manuscript_id, c.version_id, c.distance)
                 for c in baseline[i][:ks[i]]]
            for i in range(len(queries))
        )
        check(ok_mixed, "per-image k respected (k=1,3,10 mixed in one batch)")
        tie = rows_by_k[0]
        d8 = [c for c in tie if c.distance == 8]
        check([c.manuscript_id for c in d8] == sorted(
            c.manuscript_id for c in d8), "equal distance ordered by manuscript id")
        check(all(c.version_id == 1 for c in d8),
              "same-manuscript equal-distance versions collapse to smallest version id")
        # global ordering invariant on every row
        ordered = all(
            all((row[i - 1].distance, row[i - 1].manuscript_id) <
                (row[i].distance, row[i].manuscript_id)
                for i in range(1, len(row)))
            for row in eng_rows
        )
        check(ordered, "all rows sorted by (distance asc, manuscript id asc)")

        # --- 3. delist all-or-nothing -------------------------------------
        print("[3] delist all-or-nothing on unknown version id")
        size_before = store.size
        bad_batch = [(1, 1), (424242, 99)]  # second pair unknown
        rejected = False
        try:
            store.delist(bad_batch)
        except UnknownVersionError:
            rejected = True
        check(rejected, "unknown version id raises and returns the whole batch")
        check(store.size == size_before, "library unchanged after rejection")
        check(store.contains(1, 1), "first pair of rejected batch still present")

        # --- 4. snapshot isolation across a concurrent delist -------------
        print("[4] snapshot isolation (pin at batch start)")
        pin = store.pin_snapshot()
        valid_batch = [(333, 1), (333, 2), (777, 1), (777, 2), (1, 1)]
        new_size = store.delist(valid_batch)
        check(new_size == size_before - len(valid_batch),
              f"valid delist applied ({len(valid_batch)} versions)")
        pinned_rows = store.search_pinned(pin, queries[:4], default_k,
                                          ROUTE_ENGINE)
        pinned_ids = {
            (c.manuscript_id, c.version_id)
            for row in pinned_rows for c in row
        }
        # Pinned snapshot still contains delisted data; query 0 targets the
        # forced-tie manuscripts 333/777 which must still appear.
        check(any(m in (333, 777) for (m, v) in pinned_ids),
              "pinned batch answers against the pre-delist in-library list")
        fresh_rows, _ = store.search(queries[:4], default_k, ROUTE_ENGINE)
        fresh_ids = {
            (c.manuscript_id, c.version_id)
            for row in fresh_rows for c in row
        }
        check(not any(m in (333, 777) for (m, v) in fresh_ids),
              "new searches exclude delisted manuscripts' forced versions")
        store.unpin_snapshot(pin)

        # --- 5. post-delist agreement with a fresh Python oracle ----------
        print("[5] post-delist agreement vs recomputed Python reference")
        removed = set(valid_batch)
        reduced_lib = [row for row in library
                       if (row[1], row[2]) not in removed]
        check(len(reduced_lib) == store.size,
              "reduced library size matches native store")
        post_py = [python_reference(reduced_lib, q, default_k)
                   for q in queries]
        post_ref, _ = store.search(queries, default_k, ROUTE_REF)
        post_eng, _ = store.search(queries, default_k, ROUTE_ENGINE)
        post_ref_t = [[(c.manuscript_id, c.version_id, c.distance) for c in row]
                      for row in post_ref]
        post_eng_t = [[(c.manuscript_id, c.version_id, c.distance) for c in row]
                      for row in post_eng]
        check(post_py == post_ref_t, "ref route matches Python reference after delist")
        check(post_py == post_eng_t, "engine route matches Python reference after delist")

        # --- 6. warm-up + timings, scratch watermark, RSS, delist time ----
        print("[6] warm-up, timings and memory")
        for _ in range(3):  # warm-up both routes
            store.search(queries, default_k, ROUTE_REF)
            store.search(queries, default_k, ROUTE_ENGINE)
        repeats = 20

        def time_route(route):
            peak = 0
            t0 = time.perf_counter()
            for _ in range(repeats):
                rows, peak = store.search(queries, default_k, route)
            dt = (time.perf_counter() - t0) / repeats * 1000.0
            return dt, peak

        ref_ms, ref_scratch = time_route(ROUTE_REF)
        eng_ms, eng_scratch = time_route(ROUTE_ENGINE)
        print(f"  ref    : {ref_ms:8.3f} ms/batch  peak scratch "
              f"{ref_scratch/1024:8.1f} KiB")
        print(f"  engine : {eng_ms:8.3f} ms/batch  peak scratch "
              f"{eng_scratch/1024:8.1f} KiB")
        print(f"  speedup: {ref_ms/eng_ms:6.2f}x")

        # Delist timing on a 400-version batch over the current snapshot.
        targets = [(m, 1) for m in range(2, 402) if store.contains(m, 1)]
        t0 = time.perf_counter()
        after = store.delist(targets)
        delist_ms = (time.perf_counter() - t0) * 1000.0
        print(f"  delist : {delist_ms:8.3f} ms for {len(targets)} versions "
              f"({store.size + len(targets)} -> {after})")

    rss_kb = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    report = {
        "fixture_versions": len(library),
        "queries": len(queries),
        "k": default_k,
        "cpu": NativeStore.cpu_features(),
        "ref_ms_per_batch": round(ref_ms, 3),
        "engine_ms_per_batch": round(eng_ms, 3),
        "speedup": round(ref_ms / eng_ms, 2),
        "ref_peak_scratch_kib": round(ref_scratch / 1024, 1),
        "engine_peak_scratch_kib": round(eng_scratch / 1024, 1),
        "process_peak_rss_mib": round(rss_kb / 1024, 1),
        "delist_ms": round(delist_ms, 3),
        "delist_batch_size": len(targets),
        "failures": failures,
    }
    out_path = os.path.join(ROOT, "data", "verification_report.json")
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(report, f, indent=2)
    print(f"\nreport -> {out_path}")
    print(json.dumps(report, indent=2))
    if failures:
        print(f"\n{len(failures)} CHECK(S) FAILED")
        return 1
    print("\nALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
