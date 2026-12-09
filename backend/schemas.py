# SPDX-License-Identifier: MIT
"""Pydantic schemas for the phash duplicate-lookup API."""
from __future__ import annotations

import re
from typing import Literal

from pydantic import BaseModel, Field, field_validator

_HEX64 = re.compile(r"^0x[0-9a-fA-F]{1,16}$")
MASK64 = (1 << 64) - 1


def parse_hash64(value: str | int) -> int:
    """Accept a hex string (with or without 0x) or a non-negative 64-bit int."""
    if isinstance(value, int):
        h = value
    elif isinstance(value, str):
        v = value.strip().lower()
        if not v.startswith("0x"):
            v = "0x" + v
        if not _HEX64.match(v):
            raise ValueError(
                f"invalid 64-bit hex hash {value!r}; expected e.g. 0x9f86d081884c7d65")
        h = int(v, 16)
    else:
        raise ValueError("hash must be a hex string or integer")
    if not 0 <= h <= MASK64:
        raise ValueError("hash exceeds 64 bits")
    return h


class QueryImage(BaseModel):
    hash: str = Field(
        ..., description="64-bit perceptual hash as hex, e.g. 0x9f86d081884c7d65")
    k: int = Field(
        default=5, ge=1, le=1000,
        description="candidate count for this image (one slot per manuscript)")

    @field_validator("hash")
    @classmethod
    def _valid_hash(cls, v: str) -> str:
        parse_hash64(v)
        return v.strip().lower()


class SearchRequest(BaseModel):
    images: list[QueryImage] = Field(..., min_length=1, max_length=4096)
    route: Literal["ref", "engine", "both"] = Field(
        default="both",
        description="ref = exhaustive C++ oracle; engine = accelerated C++ "
                    "kernel; both runs both for cross-checking")


class Candidate(BaseModel):
    manuscript_id: int
    version_id: int
    distance: int = Field(..., description="Hamming distance 0..64")


class QueryResult(BaseModel):
    index: int
    hash: str
    k: int
    candidates: list[Candidate]


class SearchResponse(BaseModel):
    library_size: int
    route: str
    results: list[QueryResult]
    peak_scratch_bytes: int
    elapsed_ms: float
    cpu: dict[str, bool]


class DelistTarget(BaseModel):
    manuscript_id: int = Field(..., ge=0, le=(1 << 32) - 1)
    version_id: int = Field(..., ge=0, le=(1 << 32) - 1)


class DelistRequest(BaseModel):
    targets: list[DelistTarget] = Field(..., min_length=1)


class DelistResponse(BaseModel):
    removed: int
    library_size_before: int
    library_size_after: int
    elapsed_ms: float
    status: Literal["applied"] = "applied"


class DelistRejected(BaseModel):
    detail: str
    unknown: list[DelistTarget]
    library_size: int
    status: Literal["rejected"] = "rejected"


class StatusResponse(BaseModel):
    library_size: int
    cpu: dict[str, bool]
    active_snapshot: str
