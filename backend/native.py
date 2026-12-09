# SPDX-License-Identifier: MIT
"""ctypes binding to the native phash engine (libphash_engine.so).

The store holds one active immutable snapshot. Searches copy the shared
snapshot handle and run lock-free; delisting validates the whole batch, then
atomically swaps in a new snapshot (RCU). In-flight searches keep their copy,
so each batch answers against exactly the in-library list at batch start.
"""
from __future__ import annotations

import ctypes
import glob
import os

from .schemas import Candidate

_LIB_PATH_CANDIDATES = [
    os.environ.get("PHASH_LIB"),
    os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                 "build", "libphash_engine.so"),
]


class _CVersion(ctypes.Structure):
    _fields_ = [
        ("manuscript_id", ctypes.c_uint32),
        ("version_id", ctypes.c_uint32),
        ("hash", ctypes.c_uint64),
    ]


class _CCandidate(ctypes.Structure):
    _fields_ = [
        ("manuscript_id", ctypes.c_uint32),
        ("version_id", ctypes.c_uint32),
        ("distance", ctypes.c_int32),
    ]


class _CInventoryEdge(ctypes.Structure):
    _fields_ = [
        ("manuscript_a", ctypes.c_uint32),
        ("manuscript_b", ctypes.c_uint32),
        ("version_a", ctypes.c_uint32),
        ("version_b", ctypes.c_uint32),
        ("distance", ctypes.c_int32),
    ]


def _locate_library() -> str:
    for path in _LIB_PATH_CANDIDATES:
        if path and os.path.exists(path):
            return path
    matches = glob.glob(
        os.path.join(os.path.dirname(os.path.dirname(
            os.path.abspath(__file__))), "**", "libphash_engine.so"),
        recursive=True,
    )
    if matches:
        return matches[0]
    raise RuntimeError(
        "libphash_engine.so not found; build it with `make` first "
        "(or set PHASH_LIB to its path).")


_lib = ctypes.CDLL(_locate_library())

_lib.phash_store_create.argtypes = [ctypes.POINTER(_CVersion), ctypes.c_size_t]
_lib.phash_store_create.restype = ctypes.c_void_p
_lib.phash_store_destroy.argtypes = [ctypes.c_void_p]
_lib.phash_store_destroy.restype = None
_lib.phash_store_size.argtypes = [ctypes.c_void_p]
_lib.phash_store_size.restype = ctypes.c_size_t
_lib.phash_store_contains.argtypes = [
    ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32]
_lib.phash_store_contains.restype = ctypes.c_int
_lib.phash_store_cpu_avx2.argtypes = []
_lib.phash_store_cpu_avx2.restype = ctypes.c_int
_lib.phash_store_cpu_popcnt.argtypes = []
_lib.phash_store_cpu_popcnt.restype = ctypes.c_int

_lib.phash_search_batch.argtypes = [
    ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint64), ctypes.c_size_t,
    ctypes.c_uint32, ctypes.c_int,
    ctypes.POINTER(_CCandidate), ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint64),
]
_lib.phash_search_batch.restype = ctypes.c_int

_lib.phash_delist.argtypes = [
    ctypes.c_void_p, ctypes.POINTER(_CVersion), ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_size_t),
]
_lib.phash_delist.restype = ctypes.c_int

_lib.phash_snapshot_pin.argtypes = [ctypes.c_void_p]
_lib.phash_snapshot_pin.restype = ctypes.c_void_p
_lib.phash_search_pinned.argtypes = [
    ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint64),
    ctypes.c_size_t, ctypes.c_uint32, ctypes.c_int,
    ctypes.POINTER(_CCandidate), ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_uint32),
]
_lib.phash_search_pinned.restype = ctypes.c_int
_lib.phash_snapshot_unpin.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
_lib.phash_snapshot_unpin.restype = None

_lib.phash_inventory_run.argtypes = [
    ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_uint64)]
_lib.phash_inventory_run.restype = ctypes.c_void_p
_lib.phash_inventory_destroy.argtypes = [ctypes.c_void_p]
_lib.phash_inventory_destroy.restype = None
_lib.phash_inventory_node_count.argtypes = [ctypes.c_void_p]
_lib.phash_inventory_node_count.restype = ctypes.c_size_t
_lib.phash_inventory_edge_count.argtypes = [ctypes.c_void_p]
_lib.phash_inventory_edge_count.restype = ctypes.c_size_t
_lib.phash_inventory_group_count.argtypes = [ctypes.c_void_p]
_lib.phash_inventory_group_count.restype = ctypes.c_size_t
_lib.phash_inventory_group_size.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
_lib.phash_inventory_group_size.restype = ctypes.c_size_t
_lib.phash_inventory_group_tree_size.argtypes = [
    ctypes.c_void_p, ctypes.c_size_t]
_lib.phash_inventory_group_tree_size.restype = ctypes.c_size_t
_lib.phash_inventory_group_manuscripts.argtypes = [
    ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_uint32)]
_lib.phash_inventory_group_manuscripts.restype = None
_lib.phash_inventory_group_tree.argtypes = [
    ctypes.c_void_p, ctypes.c_size_t,
    ctypes.POINTER(_CInventoryEdge)]
_lib.phash_inventory_group_tree.restype = None

ROUTE_REF = 0
ROUTE_ENGINE = 1


class InventoryError(Exception):
    """Raised when the native inventory call rejects its arguments."""


class UnknownVersionError(Exception):
    """Raised when a delist batch names an unknown (manuscript, version)."""


class NativeStore:
    def __init__(self, versions: list[tuple[int, int, int]]):
        # versions: iterable of (hash, manuscript_id, version_id)
        arr = (_CVersion * len(versions))()
        for i, (h, m, v) in enumerate(versions):
            arr[i] = _CVersion(m, v, h)
        self._handle = _lib.phash_store_create(
            arr, len(versions)) if versions else _lib.phash_store_create(None, 0)
        if not self._handle:
            raise RuntimeError("phash_store_create returned NULL")

    def close(self) -> None:
        if self._handle:
            _lib.phash_store_destroy(self._handle)
            self._handle = 0

    def __enter__(self) -> "NativeStore":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    @property
    def size(self) -> int:
        return _lib.phash_store_size(self._handle)

    def contains(self, manuscript_id: int, version_id: int) -> bool:
        return bool(_lib.phash_store_contains(
            self._handle, manuscript_id, version_id))

    @staticmethod
    def cpu_features() -> dict[str, bool]:
        return {
            "avx2": bool(_lib.phash_store_cpu_avx2()),
            "popcnt": bool(_lib.phash_store_cpu_popcnt()),
        }

    def search(self, hashes: list[int], k: int, route: int) -> tuple[
            list[list[Candidate]], int]:
        n = len(hashes)
        hash_arr = (ctypes.c_uint64 * n)(*hashes)
        out = (_CCandidate * (n * k))()
        real = (ctypes.c_uint32 * n)()
        peak = ctypes.c_uint64(0)
        rc = _lib.phash_search_batch(
            self._handle, hash_arr, n, k, route, out, n * k, real,
            ctypes.byref(peak))
        if rc != 0:
            raise RuntimeError(f"phash_search_batch failed with code {rc}")
        rows: list[list[Candidate]] = []
        for q in range(n):
            row = [
                Candidate(
                    manuscript_id=out[q * k + j].manuscript_id,
                    version_id=out[q * k + j].version_id,
                    distance=out[q * k + j].distance,
                )
                for j in range(real[q])
            ]
            rows.append(row)
        return rows, int(peak.value)

    def search_pinned(self, pin: int, hashes: list[int], k: int,
                      route: int) -> list[list[Candidate]]:
        n = len(hashes)
        hash_arr = (ctypes.c_uint64 * n)(*hashes)
        out = (_CCandidate * (n * k))()
        real = (ctypes.c_uint32 * n)()
        rc = _lib.phash_search_pinned(
            self._handle, pin, hash_arr, n, k, route, out, n * k, real)
        if rc != 0:
            raise RuntimeError(f"phash_search_pinned failed with code {rc}")
        return [
            [
                Candidate(
                    manuscript_id=out[q * k + j].manuscript_id,
                    version_id=out[q * k + j].version_id,
                    distance=out[q * k + j].distance,
                )
                for j in range(real[q])
            ]
            for q in range(n)
        ]

    def pin_snapshot(self) -> int:
        return _lib.phash_snapshot_pin(self._handle)

    def unpin_snapshot(self, pin: int) -> None:
        _lib.phash_snapshot_unpin(self._handle, pin)

    def delist(self, targets: list[tuple[int, int]]) -> int:
        """Atomically delist (manuscript_id, version_id) pairs.

        Raises UnknownVersionError and changes nothing if any pair is absent
        from the CURRENT snapshot. Returns the new library size on success.
        """
        arr = (_CVersion * len(targets))()
        for i, (m, v) in enumerate(targets):
            arr[i] = _CVersion(m, v, 0)
        new_size = ctypes.c_size_t(0)
        rc = _lib.phash_delist(self._handle, arr, len(targets),
                               ctypes.byref(new_size))
        if rc == 1:
            raise UnknownVersionError(
                "delist rejected: at least one unknown version id; "
                "the whole batch was returned")
        if rc != 0:
            raise RuntimeError(f"phash_delist failed with code {rc}")
        return int(new_size.value)

    def inventory(self, max_distance: int) -> tuple[
            list[dict], int, int, int]:
        """Run the image-library inventory against the snapshot active now.

        Pins the active snapshot inside the native layer, so a concurrent
        delist never changes this run. Returns (groups, node_count,
        edge_count, peak_scratch_bytes). Each group is
        {"manuscripts": [...], "tree": [InventoryEdge-compatible dicts]}.
        """
        if not 0 <= max_distance <= 2:
            raise InventoryError("max_distance must be between 0 and 2")
        peak = ctypes.c_uint64(0)
        handle = _lib.phash_inventory_run(
            self._handle, max_distance, ctypes.byref(peak))
        if not handle:
            raise InventoryError(
                f"phash_inventory_run rejected max_distance={max_distance}")
        try:
            n_groups = _lib.phash_inventory_group_count(handle)
            node_count = _lib.phash_inventory_node_count(handle)
            edge_count = _lib.phash_inventory_edge_count(handle)
            groups: list[dict] = []
            for g in range(n_groups):
                size = _lib.phash_inventory_group_size(handle, g)
                m_arr = (ctypes.c_uint32 * size)()
                _lib.phash_inventory_group_manuscripts(handle, g, m_arr)
                tree_size = _lib.phash_inventory_group_tree_size(handle, g)
                e_arr = (_CInventoryEdge * tree_size)()
                _lib.phash_inventory_group_tree(handle, g, e_arr)
                groups.append({
                    "manuscripts": [int(m_arr[i]) for i in range(size)],
                    "tree": [
                        {
                            "manuscript_a": e.manuscript_a,
                            "manuscript_b": e.manuscript_b,
                            "version_a": e.version_a,
                            "version_b": e.version_b,
                            "distance": e.distance,
                        }
                        for e in e_arr
                    ],
                })
            return groups, int(node_count), int(edge_count), int(peak.value)
        finally:
            _lib.phash_inventory_destroy(handle)
