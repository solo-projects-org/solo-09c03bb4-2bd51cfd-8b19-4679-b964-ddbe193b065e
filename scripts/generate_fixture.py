#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate the fixed-seed benchmark fixture.

Outputs (JSON, deterministic for SEED):
  * 200,000 in-library versions spread over many manuscripts, including
    guaranteed same-manuscript multi-neighbour groups and equal-distance
    samples;
  * 32 incoming images (64-bit perceptual hashes) with a per-query candidate
    count;
  * the pure-Python exhaustive reference answer for every query, computed
    independently of the C++ engine, for cross-checking.

Run:  python3 -I scripts/generate_fixture.py [out_dir]
"""
import json
import os
import random
import sys
from collections import defaultdict

SEED = 20261208
N_VERSIONS = 200_000
N_MANUSCRIPTS = 40_000           # 5 versions per manuscript on average
VERSIONS_PER_MANUSCRIPT = 5
N_QUERIES = 32
DEFAULT_K = 5

MASK64 = (1 << 64) - 1


def popcount64(x: int) -> int:
    return bin(x).count("1")


def hamming(a: int, b: int) -> int:
    return popcount64(a ^ b)


def python_reference(library, query_hash, k):
    """Independent exhaustive oracle: best version per manuscript, then
    order by (distance asc, manuscript id asc), take k."""
    best = {}
    for h, m, v in library:
        d = hamming(query_hash, h)
        cur = best.get(m)
        if cur is None or d < cur[1] or (d == cur[1] and v < cur[0]):
            best[m] = (v, d)
    groups = [(m, vd[0], vd[1]) for m, vd in best.items()]
    groups.sort(key=lambda c: (c[2], c[0]))
    return groups[:k]


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "data")
    os.makedirs(out_dir, exist_ok=True)
    rng = random.Random(SEED)

    library = []  # (hash, manuscript_id, version_id)

    # ---- Regular manuscripts: crop variants derived from a base hash ------
    # Distinct flip masks per version keep variants near the base while the
    # per-version ordering stays reproducible.
    flip_masks = [
        0,
        1 << 3,
        (1 << 3) | (1 << 17),
        (1 << 3) | (1 << 17) | (1 << 41),
        (1 << 3) | (1 << 17) | (1 << 41) | (1 << 59),
    ]
    for m in range(1, N_MANUSCRIPTS + 1):
        base = rng.getrandbits(64)
        for v in range(1, VERSIONS_PER_MANUSCRIPT + 1):
            library.append((base ^ flip_masks[v - 1], m, v))
    assert len(library) == N_VERSIONS, len(library)

    # ---- Queries: a controlled mix ----------------------------------------
    queries = []
    # 24 queries are near copies of an existing manuscript base so they have
    # a tight same-manuscript neighbourhood (multi-neighbour case).
    picked_ms = rng.sample(range(1, N_MANUSCRIPTS + 1), 24)
    by_manuscript = defaultdict(list)
    for h, m, v in library:
        by_manuscript[m].append((h, v))
    for idx, m in enumerate(picked_ms):
        base = by_manuscript[m][0][0]  # v1 hash equals the base
        # perturb 1-3 bits -> close to every variant of this manuscript
        q = base ^ (1 << rng.randrange(64))
        if idx % 2 == 0:
            q ^= 1 << rng.randrange(64)
        queries.append(q)

    # 8 fully random queries; with 40k manuscripts and 64-bit hashes some of
    # these produce equal-distance groups (tie case) naturally.
    for _ in range(8):
        queries.append(rng.getrandbits(64))

    # ---- Guarantee explicit tie samples -----------------------------------
    # Query 0: two manuscripts (ids deliberately out of order) each carry TWO
    # versions at exactly distance 8. This exercises both tie rules at once:
    #   * within a manuscript, the smaller version id wins the single slot;
    #   * across manuscripts at the same distance, smaller manuscript id first.
    tie_q = rng.getrandbits(64)
    m_hi, m_lo = 777, 333
    d8_mask = (1 << 8) - 1  # lowest 8 bits set -> popcount 8
    forced = {
        (m_lo, 1): tie_q ^ d8_mask,
        (m_lo, 2): tie_q ^ d8_mask,  # same distance, larger version id
        (m_hi, 1): tie_q ^ d8_mask,
        (m_hi, 2): tie_q ^ d8_mask,
    }
    for pos, (h, mm, vv) in enumerate(library):
        new_hash = forced.get((mm, vv))
        if new_hash is not None:
            library[pos] = (new_hash, mm, vv)
    queries[0] = tie_q  # first query carries the guaranteed ties

    assert len(queries) == N_QUERIES

    # ---- Independent pure-Python exhaustive answers -----------------------
    answers = [python_reference(library, q, DEFAULT_K) for q in queries]

    # Sanity assertions on the crafted fixture properties.
    tie_answer = answers[0]
    tie_map = {c[0]: c for c in tie_answer if c[2] == 8}
    assert m_lo in tie_map and m_hi in tie_map, "forced tie pair missing"
    # Each manuscript occupies exactly one slot and keeps the smaller v.
    assert tie_map[m_lo][1] == 1 and tie_map[m_hi][1] == 1, \
        "equal-distance versions must collapse to the smallest version id"
    mids = [c[0] for c in tie_answer if c[2] == 8]
    assert mids == sorted(mids), "tie must be ordered by manuscript id"
    # Same-manuscript multi-neighbour: query 1 targets one manuscript whose 5
    # versions are all within a few bits; the best version id must be the
    # smallest among equal distances (v1 here).
    target_m = picked_ms[1]
    ans1 = answers[1]
    assert ans1[0][0] == target_m, (ans1[0], target_m)

    fixture = {
        "seed": SEED,
        "n_versions": N_VERSIONS,
        "n_manuscripts": N_MANUSCRIPTS,
        "versions_per_manuscript": VERSIONS_PER_MANUSCRIPT,
        "n_queries": N_QUERIES,
        "default_k": DEFAULT_K,
        "library": [
            {"hash": f"0x{h:016x}", "manuscript_id": m, "version_id": v}
            for h, m, v in library
        ],
        "queries": [
            {"hash": f"0x{q:016x}", "k": DEFAULT_K} for q in queries
        ],
        "python_reference": [
            [
                {"manuscript_id": m, "version_id": v, "distance": d}
                for (m, v, d) in row
            ]
            for row in answers
        ],
        "notes": {
            "tie_query_index": 0,
            "tie_manuscripts": sorted((m_lo, m_hi)),
            "near_copy_query_count": 24,
            "random_query_count": 8,
        },
    }
    out_path = os.path.join(out_dir, "fixture.json")
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(fixture, f, separators=(",", ":"))
    print(f"wrote {out_path} ({os.path.getsize(out_path)} bytes)")
    print(f"versions={N_VERSIONS} queries={N_QUERIES} "
          f"forced-tie manuscripts={sorted((m_lo, m_hi))}")


if __name__ == "__main__":
    main()
