#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Inventory correctness verification against an independent Python oracle.

The native C++ inventory and a from-scratch pure-Python implementation share no
code. Both build:
  * the manuscript graph (edge weight = closest in-library version pair within
    the Hamming cap),
  * connected components (transitive adjacency), only groups with >= 2 members,
  * a deterministic minimum spanning tree per group (Kruskal, total-distance
    minimum with fixed tie order), naming the two version ids of each edge.

Also asserts the pigeonhole no-miss guarantee directly: every in-library
version pair whose true Hamming distance is <= the cap is discovered by at
least one of the three 21/21/22-bit chunk indexes.

Run:  python3 -I tests/test_inventory.py
"""
from __future__ import annotations

import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from backend.native import NativeStore  # noqa: E402
from backend.schemas import parse_hash64  # noqa: E402

failures: list[str] = []


def check(cond: bool, msg: str) -> None:
    print(("  ok   " if cond else "  FAIL ") + msg)
    if not cond:
        failures.append(msg)


MASK64 = (1 << 64) - 1


def hamming(a: int, b: int) -> int:
    return bin((a ^ b) & MASK64).count("1")


def py_inventory(library, cap):
    """Independent oracle: brute-force pair edges, components, Kruskal MST."""
    per: dict[int, list[tuple[int, int]]] = {}
    for h, m, v in library:
        per.setdefault(m, []).append((v, h))
    mids = sorted(per)

    edges: dict[tuple[int, int], tuple[int, int, int]] = {}
    adj = {m: set() for m in mids}
    for i in range(len(mids)):
        for j in range(i + 1, len(mids)):
            a, b = mids[i], mids[j]
            best = None
            for va, ha in per[a]:
                for vb, hb in per[b]:
                    d = hamming(ha, hb)
                    if d <= cap and (best is None or
                                     (d, va, vb) < best):
                        best = (d, va, vb)
            if best is not None:
                edges[(a, b)] = best
                adj[a].add(b)
                adj[b].add(a)

    seen: set[int] = set()
    groups = []
    for m in mids:
        if m in seen:
            continue
        stack = [m]
        comp = []
        while stack:
            x = stack.pop()
            if x in seen:
                continue
            seen.add(x)
            comp.append(x)
            stack.extend(adj[x] - seen)
        comp.sort()
        if len(comp) >= 2:
            groups.append(comp)
    groups.sort(key=lambda g: g[0])

    out = []
    for comp in groups:
        cs = set(comp)
        rows = [(d, a, b, va, vb) for (a, b), (d, va, vb) in edges.items()
                if a in cs and b in cs]
        rows.sort()
        parent = {m: m for m in comp}

        def find(x):
            while parent[x] != x:
                parent[x] = parent[parent[x]]
                x = parent[x]
            return x

        tree = []
        for d, a, b, va, vb in rows:
            if find(a) != find(b):
                parent[find(a)] = find(b)
                lo, hi = min(a, b), max(a, b)
                v_lo = va if lo == a else vb
                v_hi = vb if hi == b else va
                tree.append((d, lo, hi, v_lo, v_hi))
        tree.sort()
        out.append((tuple(comp), tuple(tree)))
    return tuple(out), len(mids), len(edges)


def native_inventory(store, cap):
    groups, nodes, edges, _peak = store.inventory(cap)
    norm = tuple(sorted(
        ((tuple(g["manuscripts"]),
          tuple(sorted((e["distance"], e["manuscript_a"],
                        e["manuscript_b"], e["version_a"], e["version_b"])
                       for e in g["tree"])))
         for g in groups), key=lambda x: x[0][0]))
    return norm, nodes, edges


def main() -> int:
    rng = random.Random(20261209)

    print("[1] no-miss guarantee of the three chunk indexes (exhaustive)")
    parts = ((0, (1 << 21) - 1), (21, (1 << 21) - 1), (42, (1 << 22) - 1))
    misses = 0
    for _ in range(200_000):
        a, b = rng.getrandbits(64), rng.getrandbits(64)
        d = hamming(a, b)
        if d <= 2:
            shared = any(((a >> s) & m) == ((b >> s) & m) for s, m in parts)
            if not shared:
                misses += 1
    check(misses == 0, "every d<=2 pair shares >=1 of the 3 chunks (200k pairs)")

    print("[2] hand-built topology across thresholds 0..2")
    hand = [
        (0x0000000000000000, 1, 1), (0x0000000000000001, 1, 2),
        (0x0000000000000003, 2, 1),
        (0x8000000000000000, 3, 1),
        (0xFFFFFFFF00000000, 4, 1),
        (0x0000000000000F00, 5, 1),
        (0x0000000000000F01, 6, 1),
    ]
    with NativeStore(hand) as store:
        for cap in range(3):
            exp = py_inventory(hand, cap)
            got = native_inventory(store, cap)
            check(got == exp, f"hand topology matches oracle at cap={cap}")

    print("[3] randomized libraries (variants + duplicates + random hashes)")
    for trial in range(80):
        lib = []
        ids = rng.sample(range(1, 80), rng.randint(1, 16))
        for m in ids:
            base = rng.getrandbits(64)
            for v in range(1, rng.randint(1, 4) + 1):
                if rng.random() < 0.75:
                    h = base
                    for _ in range(rng.randint(0, 3)):
                        h ^= 1 << rng.randrange(64)
                else:
                    h = rng.getrandbits(64)
                lib.append((h, m, v))
        if rng.random() < 0.5 and len(ids) >= 2:
            a, b = rng.sample(ids, 2)
            lib.append((next(h for h, m, v in lib if m == a), b, 99))
        with NativeStore(lib) as store:
            for cap in range(3):
                exp = py_inventory(lib, cap)
                got = native_inventory(store, cap)
                check(got == exp,
                      f"trial {trial} cap {cap}: groups/MST/versions identical")

    print("[4] stock 200k fixture: structural invariants and forced group")
    fixture_path = os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
        "data", "fixture.json")
    import json
    with open(fixture_path, encoding="utf-8") as f:
        fixture = json.load(f)
    library = [
        (parse_hash64(r["hash"]), r["manuscript_id"], r["version_id"])
        for r in fixture["library"]
    ]
    lmap = {(m, v): h for h, m, v in library}
    with NativeStore(library) as store:
        for cap in range(3):
            groups, nodes, edges, peak = store.inventory(cap)
            check(nodes == 40_000, f"cap {cap}: 40k manuscript nodes")
            check(peak <= 64 * 1024 * 1024,
                  f"cap {cap}: scratch {peak/1024/1024:.1f} MiB <= 64 MiB")
            for g in groups:
                check(len(g["manuscripts"]) >= 2,
                      "only groups with >= 2 manuscripts are listed")
                check(g["manuscripts"] == sorted(g["manuscripts"]),
                      "manuscript ids ascending")
                check(len(g["tree"]) == len(g["manuscripts"]) - 1,
                      "tree is minimal (members-1 edges)")
                connected = set()
                for e in g["tree"]:
                    check(e["distance"] <= cap, "edge within requested cap")
                    check(hamming(lmap[(e["manuscript_a"], e["version_a"])],
                                  lmap[(e["manuscript_b"], e["version_b"])])
                          == e["distance"],
                          "named version pair realizes the edge distance")
                    connected.add(e["manuscript_a"])
                    connected.add(e["manuscript_b"])
                check(connected == set(g["manuscripts"]),
                      "tree connects every member of the group")
        groups2, _, _, _ = store.inventory(2)
        hit = [g for g in groups2 if g["manuscripts"] == [333, 777]]
        check(len(hit) == 1 and hit[0]["tree"][0]["distance"] == 0,
              "forced shared-hash pair 333/777 connected at distance 0")

    if failures:
        print(f"\n{len(failures)} INVENTORY CHECK(S) FAILED")
        return 1
    print("\nALL INVENTORY CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
