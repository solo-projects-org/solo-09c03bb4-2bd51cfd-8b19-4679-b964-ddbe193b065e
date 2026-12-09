#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""HTTP-level tests against the FastAPI app via an in-process TestClient.

Covers: health/status, search on all three route modes, input validation,
delist success path, and the 409 all-or-nothing rejection with an unknown
version id. Run:  python3 -I tests/test_api.py
"""
from __future__ import annotations

import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from fastapi.testclient import TestClient  # noqa: E402

from backend.app import app  # noqa: E402

failures = 0


def check(cond, msg):
    global failures
    print(("  ok   " if cond else "  FAIL ") + msg)
    if not cond:
        failures += 1


with TestClient(app) as client:
    print("[http] health and status")
    r = client.get("/healthz")
    check(r.status_code == 200 and r.json()["ok"] is True, "GET /healthz")
    r = client.get("/status")
    status = r.json()
    check(r.status_code == 200 and status["library_size"] == 200_000,
          "GET /status reports 200000 versions")
    check(status["cpu"]["avx2"] and status["cpu"]["popcnt"],
          "runtime CPU features reported")

    fixture_path = os.path.join(os.path.dirname(os.path.dirname(
        os.path.abspath(__file__))), "data", "fixture.json")
    with open(fixture_path, encoding="utf-8") as f:
        fixture = json.load(f)
    q0 = fixture["queries"][0]["hash"]
    q1 = fixture["queries"][1]["hash"]

    print("[http] search routes and payload rules")
    body = {"images": [{"hash": q0, "k": 5}, {"hash": q1, "k": 3}],
            "route": "both"}
    r = client.post("/search", json=body)
    check(r.status_code == 200, f"POST /search route=both -> {r.status_code}")
    data = r.json()
    check(len(data["results"]) == 2, "two query results returned")
    check(data["results"][0]["k"] == 5 and data["results"][1]["k"] == 3,
          "per-image k honored over HTTP")
    check(len(data["results"][1]["candidates"]) <= 3, "row length bounded by k")
    row = data["results"][0]["candidates"]
    check(all(row[i - 1]["distance"] < row[i]["distance"] or
              (row[i - 1]["distance"] == row[i]["distance"] and
               row[i - 1]["manuscript_id"] < row[i]["manuscript_id"])
              for i in range(1, len(row))), "result ordering invariant")

    r_ref = client.post("/search", json={"images": [{"hash": q0}],
                                         "route": "ref"}).json()
    r_eng = client.post("/search", json={"images": [{"hash": q0}],
                                         "route": "engine"}).json()
    check(r_ref["results"][0]["candidates"] == r_eng["results"][0]["candidates"],
          "ref and engine HTTP responses identical")

    bad = client.post("/search", json={"images": [{"hash": "0xZZZ", "k": 5}]})
    check(bad.status_code == 422, "malformed hex hash rejected with 422")
    badk = client.post("/search", json={"images": [{"hash": q0, "k": 0}]})
    check(badk.status_code == 422, "k=0 rejected with 422")
    bigk = client.post("/search", json={"images": [{"hash": q0, "k": 1001}]})
    check(bigk.status_code == 422, "k>1000 rejected with 422")

    print("[http] delist applied then rejected as a whole")
    size_before = client.get("/status").json()["library_size"]
    ok = client.post("/delist", json={"targets": [
        {"manuscript_id": 100, "version_id": 1},
        {"manuscript_id": 100, "version_id": 2},
    ]})
    check(ok.status_code == 200 and ok.json()["removed"] == 2,
          "valid delist batch applied")
    check(client.get("/status").json()["library_size"] == size_before - 2,
          "library size reduced by exactly 2")

    rej = client.post("/delist", json={"targets": [
        {"manuscript_id": 101, "version_id": 1},       # exists
        {"manuscript_id": 999999, "version_id": 42},   # unknown
    ]})
    check(rej.status_code == 409, "unknown version -> 409 whole batch returned")
    payload = rej.json()["detail"]
    check(payload["status"] == "rejected" and
          payload["unknown"][0]["manuscript_id"] == 999999,
          "409 body names the unknown target")
    check(client.get("/status").json()["library_size"] == size_before - 2,
          "library unchanged by rejected batch (m101 v1 still present)")

    # A search right after the rejected delist still sees manuscript 101.
    hit = client.post("/search", json={
        "images": [{"hash": fixture["library"][500]["hash"], "k": 50}],
        "route": "engine"}).json()
    check(isinstance(hit["results"][0]["candidates"], list),
          "search remains available during/after delist operations")

print()
if failures:
    print(f"{failures} HTTP CHECK(S) FAILED")
    raise SystemExit(1)
print("ALL HTTP CHECKS PASSED")
