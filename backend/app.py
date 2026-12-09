# SPDX-License-Identifier: MIT
"""FastAPI application: 64-bit perceptual-hash duplicate lookup.

Endpoints:
  GET  /healthz           liveness
  GET  /status            active snapshot size and CPU features
  POST /search            batch lookup (route ref | engine | both)
  POST /delist            atomic batch delist, all-or-nothing
  POST /inventory         shared-image manuscript groups + MST connections

Snapshot semantics: every search takes the shared handle of the snapshot that
is active at the moment the batch starts. A concurrent delist swaps a new
snapshot atomically; the running batch keeps answering against the old one.
"""
from __future__ import annotations

import json
import os
import time
from contextlib import asynccontextmanager

from fastapi import FastAPI, HTTPException

from .native import (NativeStore, ROUTE_ENGINE, ROUTE_REF,
                     UnknownVersionError)
from .schemas import (Candidate, DelistRejected, DelistRequest,
                      DelistResponse, InventoryEdge, InventoryGroup,
                      InventoryRequest, InventoryResponse, QueryResult,
                      SearchRequest, SearchResponse, StatusResponse,
                      parse_hash64)

FIXTURE_PATH = os.environ.get(
    "PHASH_FIXTURE",
    os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                 "data", "fixture.json"))


def load_library(path: str) -> list[tuple[int, int, int]]:
    with open(path, "r", encoding="utf-8") as f:
        fixture = json.load(f)
    return [
        (parse_hash64(row["hash"]), int(row["manuscript_id"]),
         int(row["version_id"]))
        for row in fixture["library"]
    ]


@asynccontextmanager
async def lifespan(app: FastAPI):
    versions = load_library(FIXTURE_PATH)
    app.state.store = NativeStore(versions)
    app.state.cpu = NativeStore.cpu_features()
    app.state.snapshot_epoch = 0
    yield
    app.state.store.close()


app = FastAPI(
    title="phash duplicate lookup",
    version="1.0.0",
    description="64-bit perceptual hash duplicate lookup with a native C++ "
                "engine; one candidate slot per manuscript.",
    lifespan=lifespan,
)


def _group_by_k(images):
    """Return (hashes, ks, group_of_index). Per-k groups map to one native
    batch call each; results are reassembled in request order."""
    hashes = [parse_hash64(img.hash) for img in images]
    ks = [img.k for img in images]
    return hashes, ks


def _run_route(store: NativeStore, hashes, ks, route: int):
    """Run one native route over images that may carry different k values."""
    order: list[int] = []
    rows_by_index: dict[int, list[Candidate]] = {}
    peak = 0
    distinct_ks = sorted(set(ks))
    for k in distinct_ks:
        idxs = [i for i, kk in enumerate(ks) if kk == k]
        sub_hashes = [hashes[i] for i in idxs]
        rows, peak_scratch = store.search(sub_hashes, k, route)
        peak = max(peak, peak_scratch)
        for local, global_idx in enumerate(idxs):
            rows_by_index[global_idx] = rows[local]
            order.append(global_idx)
    assembled = [rows_by_index[i] for i in range(len(hashes))]
    return assembled, peak


@app.get("/healthz")
def healthz():
    return {"ok": True}


@app.get("/status", response_model=StatusResponse)
def status():
    store: NativeStore = app.state.store
    return StatusResponse(
        library_size=store.size,
        cpu=app.state.cpu,
        active_snapshot=f"epoch-{app.state.snapshot_epoch}",
    )


@app.post("/search", response_model=SearchResponse)
def search(req: SearchRequest):
    store: NativeStore = app.state.store
    hashes, ks = _group_by_k(req.images)

    started = time.perf_counter()
    if req.route == "ref":
        rows, peak = _run_route(store, hashes, ks, ROUTE_REF)
        route_name = "ref"
    elif req.route == "engine":
        rows, peak = _run_route(store, hashes, ks, ROUTE_ENGINE)
        route_name = "engine"
    else:
        ref_rows, ref_peak = _run_route(store, hashes, ks, ROUTE_REF)
        eng_rows, eng_peak = _run_route(store, hashes, ks, ROUTE_ENGINE)
        if ref_rows != eng_rows:
            # Should never happen: the two routes are contractually identical.
            raise HTTPException(500, "native routes disagree")
        rows, peak, route_name = ref_rows, max(ref_peak, eng_peak), "both"
    elapsed_ms = (time.perf_counter() - started) * 1000.0

    results = [
        QueryResult(index=i, hash=req.images[i].hash, k=ks[i],
                    candidates=rows[i])
        for i in range(len(hashes))
    ]
    return SearchResponse(
        library_size=store.size,
        route=route_name,
        results=results,
        peak_scratch_bytes=peak,
        elapsed_ms=elapsed_ms,
        cpu=app.state.cpu,
    )


@app.post("/delist", response_model=DelistResponse,
          responses={409: {"model": DelistRejected}})
def delist(req: DelistRequest):
    store: NativeStore = app.state.store
    before = store.size
    targets = [(t.manuscript_id, t.version_id) for t in req.targets]
    started = time.perf_counter()
    try:
        after = store.delist(targets)
    except UnknownVersionError:
        # Identify which pairs are unknown for a precise error body.
        unknown = [
            t for t in req.targets
            if not _exists(store, t.manuscript_id, t.version_id)
        ]
        raise HTTPException(
            status_code=409,
            detail=DelistRejected(
                detail="unknown version id; the whole batch was returned "
                       "and nothing was delisted",
                unknown=unknown,
                library_size=store.size,
            ).model_dump(),
        )
    elapsed_ms = (time.perf_counter() - started) * 1000.0
    app.state.snapshot_epoch += 1
    return DelistResponse(
        removed=before - after,
        library_size_before=before,
        library_size_after=after,
        elapsed_ms=elapsed_ms,
    )


def _exists(store: NativeStore, manuscript_id: int, version_id: int) -> bool:
    return store.contains(manuscript_id, version_id)


@app.post("/inventory", response_model=InventoryResponse)
def inventory(req: InventoryRequest):
    """Image-library inventory.

    Groups manuscripts whose in-library versions are connected by Hamming
    distance <= max_distance (transitive closure), and returns the minimum
    spanning tree of each group with >= 2 members. The run pins the snapshot
    active at request start: concurrent delists swap a new snapshot but never
    alter this answer; the next inventory recomputes against the updated list.
    """
    store: NativeStore = app.state.store
    started = time.perf_counter()
    groups_raw, node_count, edge_count, peak_scratch = store.inventory(
        req.max_distance)
    elapsed_ms = (time.perf_counter() - started) * 1000.0
    groups = [
        InventoryGroup(
            manuscripts=g["manuscripts"],
            tree=[InventoryEdge(**e) for e in g["tree"]],
        )
        for g in groups_raw
    ]
    return InventoryResponse(
        library_size=store.size,
        max_distance=req.max_distance,
        group_count=len(groups),
        groups=groups,
        node_count=node_count,
        edge_count=edge_count,
        peak_scratch_bytes=peak_scratch,
        elapsed_ms=elapsed_ms,
        cpu=app.state.cpu,
        active_snapshot=f"epoch-{app.state.snapshot_epoch}",
    )
