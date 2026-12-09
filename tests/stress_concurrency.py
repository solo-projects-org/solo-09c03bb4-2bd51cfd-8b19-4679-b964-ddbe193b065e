#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Concurrency stress test for snapshot isolation.

Two parts:
  A. Deterministic pin test: a snapshot pinned BEFORE a delist must keep
     answering from the old in-library list, while fresh searches use the
     new snapshot. This is the "each batch only sees the list at batch start"
     guarantee, exercised directly through the native pin API.
  B. Free-running stress: searcher threads and a delister thread hit the same
     store for a few seconds. No exception may escape, every response must
     keep the structural invariants (ordering, row length <= k, distances in
     0..64), and once a manuscript is fully delisted, subsequent fresh
     searches must never return it.

Run:  python3 -I tests/stress_concurrency.py
"""
from __future__ import annotations

import json
import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from backend.native import (NativeStore, ROUTE_ENGINE, ROUTE_REF,  # noqa: E402
                            UnknownVersionError)
from backend.schemas import parse_hash64  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
failures: list[str] = []


def check(cond: bool, msg: str) -> None:
    print(("  ok   " if cond else "  FAIL ") + msg)
    if not cond:
        failures.append(msg)


def structural_ok(rows, k: int) -> bool:
    for row in rows:
        if len(row) > k:
            return False
        for c in row:
            if not 0 <= c.distance <= 64:
                return False
        for i in range(1, len(row)):
            a, b = row[i - 1], row[i]
            if (a.distance, a.manuscript_id) >= (b.distance, b.manuscript_id):
                return False
    return True


def main() -> int:
    with open(os.path.join(ROOT, "data", "fixture.json"), encoding="utf-8") as f:
        fixture = json.load(f)
    library = [
        (parse_hash64(r["hash"]), r["manuscript_id"], r["version_id"])
        for r in fixture["library"]
    ]
    queries = [parse_hash64(q["hash"]) for q in fixture["queries"]]
    k = fixture["default_k"]

    with NativeStore(library) as store:
        # Index versions per manuscript for whole-manuscript delists.
        per_ms: dict[int, list[tuple[int, int]]] = {}
        for h, m, v in library:
            per_ms.setdefault(m, []).append((m, v))
        hash_of_ms = {m: next(h for h, mm, v in library if mm == m)
                      for m in (333, 777, 1, 2)}

        # ---- Part A: deterministic pin / delist / fresh ordering --------
        print("[A] snapshot pin survives a concurrent delist")
        pin = store.pin_snapshot()
        target = per_ms[333]  # all 5 versions of manuscript 333
        size_before = store.size
        new_size = store.delist(target)
        check(new_size == size_before - len(target), "whole-manuscript delist applied")

        pinned = store.search_pinned(pin, [hash_of_ms[333]], k, ROUTE_ENGINE)
        check(any(c.manuscript_id == 333 for c in pinned[0]),
              "pinned batch still sees the pre-delist manuscript (distance 0)")
        check(pinned[0][0].manuscript_id == 333 and pinned[0][0].distance == 0,
              "pinned batch ranks pre-delist manuscript first at distance 0")

        fresh, _ = store.search([hash_of_ms[333]], k, ROUTE_ENGINE)
        check(all(c.manuscript_id != 333 for c in fresh[0]),
              "fresh batch excludes the fully delisted manuscript")
        store.unpin_snapshot(pin)

        # Ref and engine agree on the new snapshot under the pin boundary.
        ref_rows, _ = store.search(queries, k, ROUTE_REF)
        eng_rows, _ = store.search(queries, k, ROUTE_ENGINE)
        check(ref_rows == eng_rows, "both routes agree after the delist")

        # ---- Part B: free-running concurrency stress --------------------
        print("[B] concurrent searchers + delister stress")
        stop = threading.Event()
        errors: list[str] = []
        delisted_ms: set[int] = set()
        delist_lock = threading.Lock()
        counter = {"search": 0, "delist": 0, "rejected": 0}

        def searcher(route: int) -> None:
            while not stop.is_set():
                try:
                    rows, _ = store.search(queries, k, route)
                    if not structural_ok(rows, k):
                        errors.append(f"structural violation on route {route}")
                        return
                    # NOTE: under snapshot isolation a batch may legitimately
                    # return a manuscript that another thread delists after the
                    # batch started, so absence is only asserted once all
                    # delists have finished (below).
                    counter["search"] += 1
                except Exception as exc:  # pragma: no cover - failure path
                    errors.append(f"searcher exception: {exc!r}")
                    return

        def delister() -> None:
            # Walk manuscripts from a high id downward, skipping 333 (already
            # gone) and the ones reserved for later checks.
            candidates = sorted(per_ms.keys(), reverse=True)
            idx = 0
            while not stop.is_set() and idx < len(candidates):
                m = candidates[idx]
                idx += 1
                if m in (333, 777, 1, 2):
                    continue
                batch = per_ms[m]
                try:
                    store.delist(batch)
                    with delist_lock:
                        delisted_ms.add(m)
                    counter["delist"] += 1
                except UnknownVersionError:
                    counter["rejected"] += 1
                except Exception as exc:  # pragma: no cover - failure path
                    errors.append(f"delister exception: {exc!r}")
                    return
                time.sleep(0)  # yield to encourage interleaving

        threads = [threading.Thread(target=searcher, args=(ROUTE_REF,)),
                   threading.Thread(target=searcher, args=(ROUTE_ENGINE,)),
                   threading.Thread(target=searcher, args=(ROUTE_ENGINE,)),
                   threading.Thread(target=delister)]
        t0 = time.perf_counter()
        for t in threads:
            t.start()
        time.sleep(5.0)
        stop.set()
        for t in threads:
            t.join(timeout=30)
        elapsed = time.perf_counter() - t0
        check(not errors, "no exceptions or invariant violations "
              f"({'; '.join(errors[:3]) if errors else 'clean'})")
        check(not any(t.is_alive() for t in threads), "all threads finished")
        print(f"  {counter['search']} searches, {counter['delist']} delists, "
              f"{counter['rejected']} rejected batches in {elapsed:.1f}s")

        # Final deterministic check after the storm.
        gone_now = sorted(delisted_ms)[:5]
        if gone_now:
            probe_q = hash_of_ms.get(gone_now[0])
            if probe_q is None:
                probe_q = next(h for h, mm, v in library if mm == gone_now[0])
            rows, _ = store.search([probe_q], k, ROUTE_ENGINE)
            check(all(c.manuscript_id != gone_now[0] for c in rows[0]),
                  f"manuscript {gone_now[0]} stays excluded after the storm")

    if failures:
        print(f"\n{len(failures)} CONCURRENCY CHECK(S) FAILED")
        return 1
    print("\nALL CONCURRENCY CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
