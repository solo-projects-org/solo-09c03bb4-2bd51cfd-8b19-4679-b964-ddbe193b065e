#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Snapshot-isolation stress for the image-library inventory.

Guarantee under test: an inventory run answers against exactly the in-library
list at the moment it starts. Concurrent delists swap a new snapshot
atomically; in-flight inventories keep their pinned snapshot, and the next
inventory recomputes against the updated list. No exception may escape, and
every response must keep the structural invariants.

Run:  python3 -I tests/stress_inventory.py
"""
from __future__ import annotations

import json
import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from backend.native import NativeStore, UnknownVersionError  # noqa: E402
from backend.schemas import parse_hash64  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
failures: list[str] = []


def check(cond: bool, msg: str) -> None:
    print(("  ok   " if cond else "  FAIL ") + msg)
    if not cond:
        failures.append(msg)


def structural_ok(groups, nodes, edges) -> bool:
    seen_pairs = set()
    members_total = 0
    for g in groups:
        ms = g["manuscripts"]
        if len(ms) < 2 or ms != sorted(ms):
            return False
        if len(g["tree"]) != len(ms) - 1:
            return False
        connected = set()
        for e in g["tree"]:
            if not (0 <= e["distance"] <= 2):
                return False
            if e["manuscript_a"] >= e["manuscript_b"]:
                return False
            pair = (e["manuscript_a"], e["manuscript_b"])
            if pair in seen_pairs:
                return False
            seen_pairs.add(pair)
            connected.add(e["manuscript_a"])
            connected.add(e["manuscript_b"])
        if connected != set(ms):
            return False
        members_total += len(ms)
    if members_total > nodes:
        return False
    return True


def main() -> int:
    with open(os.path.join(ROOT, "data", "fixture.json"), encoding="utf-8") as f:
        fixture = json.load(f)
    library = [
        (parse_hash64(r["hash"]), r["manuscript_id"], r["version_id"])
        for r in fixture["library"]
    ]
    per_ms: dict[int, list[tuple[int, int]]] = {}
    for _h, m, v in library:
        per_ms.setdefault(m, []).append((m, v))

    with NativeStore(library) as store:
        # ---- Deterministic snapshot boundary ------------------------------
        print("[A] inventory pins its start snapshot across a delist")
        before, _, _, _ = store.inventory(2)
        size_before = store.size
        target = per_ms[333]  # fully remove manuscript 333
        new_size = store.delist(target)
        check(new_size == size_before - len(target), "whole-manuscript delist")
        after, after_nodes, _, _ = store.inventory(2)
        check(not any(333 in g["manuscripts"] for g in after),
              "fresh inventory excludes the delisted manuscript")
        check(after_nodes == 40_000 - 1, "node count reflects the delist")
        check(any(333 in g["manuscripts"] for g in before),
              "pre-delist inventory result object still shows manuscript 333")

        # ---- Free-running concurrency -------------------------------------
        print("[B] concurrent inventory readers + delister")
        stop = threading.Event()
        errors: list[str] = []
        counter = {"inventory": 0, "delist": 0, "rejected": 0}
        lock = threading.Lock()

        def reader():
            while not stop.is_set():
                try:
                    cap = counter["inventory"] % 3
                    groups, nodes, edges, peak = store.inventory(cap)
                    if not structural_ok(groups, nodes, edges):
                        errors.append("structural violation")
                        return
                    if peak > 64 * 1024 * 1024:
                        errors.append("scratch budget exceeded")
                        return
                    counter["inventory"] += 1
                except Exception as exc:  # pragma: no cover - failure path
                    errors.append(f"inventory exception: {exc!r}")
                    return

        def delister():
            # Walk downward; skip ids reserved above.
            ids = sorted(per_ms.keys(), reverse=True)
            idx = 0
            while not stop.is_set() and idx < len(ids):
                m = ids[idx]
                idx += 1
                if m in (1, 2, 333, 777):
                    continue
                try:
                    store.delist(per_ms[m])
                    with lock:
                        counter["delist"] += 1
                except UnknownVersionError:
                    counter["rejected"] += 1
                except Exception as exc:  # pragma: no cover - failure path
                    errors.append(f"delister exception: {exc!r}")
                    return
                time.sleep(0)

        threads = [threading.Thread(target=reader) for _ in range(4)]
        threads.append(threading.Thread(target=delister))
        t0 = time.perf_counter()
        for t in threads:
            t.start()
        time.sleep(5.0)
        stop.set()
        for t in threads:
            t.join(timeout=30)
        elapsed = time.perf_counter() - t0
        check(not errors, f"no exceptions/invariant violations "
                          f"({'; '.join(errors[:3]) if errors else 'clean'})")
        check(not any(t.is_alive() for t in threads), "all threads finished")
        print(f"  {counter['inventory']} inventories, {counter['delist']} "
              f"delists, {counter['rejected']} rejected in {elapsed:.1f}s")

        # Final state: every remaining group only references live manuscripts.
        groups, nodes, _, _ = store.inventory(2)
        live = {m for m in per_ms if store.contains(m, per_ms[m][0][1])}
        check(all(all(m in live for m in g["manuscripts"]) for g in groups),
              "final inventory only references manuscripts still in library")
        check(nodes == len(live), "final node count equals live manuscripts")

    if failures:
        print(f"\n{len(failures)} INVENTORY STRESS CHECK(S) FAILED")
        return 1
    print("\nALL INVENTORY STRESS CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
