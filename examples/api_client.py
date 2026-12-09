#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Callable API example in Python (uses only the standard library).

Usage:  python3 -I examples/api_client.py [base_url]
"""
from __future__ import annotations

import json
import sys
import urllib.error
import urllib.request

BASE = sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:8000"


def post(path: str, payload: dict) -> tuple[int, dict]:
    req = urllib.request.Request(
        BASE + path,
        data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read().decode("utf-8"))


def get(path: str) -> dict:
    with urllib.request.urlopen(BASE + path) as resp:
        return json.loads(resp.read().decode("utf-8"))


def main() -> None:
    print("status:", get("/status"))

    status, body = post("/search", {
        "route": "both",
        "images": [
            {"hash": "0x9f86d081884c7d65", "k": 5},
            {"hash": "0x0000000000000000", "k": 3},
        ],
    })
    print(f"search HTTP {status}, {body['elapsed_ms']:.3f} ms, "
          f"peak scratch {body['peak_scratch_bytes']} bytes")
    for result in body["results"]:
        print(f"  query {result['index']} ({result['hash']}, k={result['k']}):")
        for c in result["candidates"]:
            print(f"    manuscript={c['manuscript_id']:<6d} "
                  f"best_version={c['version_id']:<3d} distance={c['distance']}")

    status, body = post("/delist", {"targets": [
        {"manuscript_id": 100, "version_id": 1},
        {"manuscript_id": 100, "version_id": 2},
    ]})
    print("delist ok:", status, body)

    status, body = post("/delist", {"targets": [
        {"manuscript_id": 101, "version_id": 1},
        {"manuscript_id": 999999, "version_id": 42},
    ]})
    print(f"delist rejected as expected: HTTP {status}")
    print("  detail:", body["detail"])

    status, body = post("/inventory", {"max_distance": 2})
    print(f"inventory HTTP {status}: {body['group_count']} group(s) over "
          f"{body['node_count']} manuscripts, {body['edge_count']} edges, "
          f"{body['elapsed_ms']:.3f} ms, "
          f"scratch {body['peak_scratch_bytes']} bytes")
    for group in body["groups"][:5]:
        print(f"  group {group['manuscripts']}:")
        for e in group["tree"]:
            print(f"    m{e['manuscript_a']}v{e['version_a']} -- "
                  f"m{e['manuscript_b']}v{e['version_b']} "
                  f"distance={e['distance']}")


if __name__ == "__main__":
    main()
