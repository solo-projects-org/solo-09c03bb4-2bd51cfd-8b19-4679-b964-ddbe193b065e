#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Callable API examples (curl). Start the service first:
#   docker compose up --build      # or: make run
set -euo pipefail

BASE="${BASE:-http://127.0.0.1:8000}"

echo "== health =="
curl -sS "$BASE/healthz"; echo

echo "== status (library size, CPU dispatch) =="
curl -sS "$BASE/status"; echo

echo "== batch search: two hex 64-bit hashes, per-image candidate counts =="
curl -sS -X POST "$BASE/search" \
  -H 'Content-Type: application/json' \
  -d '{
        "route": "both",
        "images": [
          {"hash": "0x9f86d081884c7d65", "k": 5},
          {"hash": "0x0000000000000000", "k": 3}
        ]
      }'; echo

echo "== accelerated engine route only =="
curl -sS -X POST "$BASE/search" \
  -H 'Content-Type: application/json' \
  -d '{"route": "engine", "images": [{"hash": "0xdeadbeefdeadbeef", "k": 5}]}'; echo

echo "== batch delist (atomic; unknown version id rejects the whole batch) =="
curl -sS -X POST "$BASE/delist" \
  -H 'Content-Type: application/json' \
  -d '{"targets": [
        {"manuscript_id": 100, "version_id": 1},
        {"manuscript_id": 100, "version_id": 2}
      ]}'; echo

echo "== delist with an unknown version id -> HTTP 409, nothing removed =="
curl -sS -o /tmp/phash_409.json -w 'HTTP %{http_code}\n' \
  -X POST "$BASE/delist" \
  -H 'Content-Type: application/json' \
  -d '{"targets": [
        {"manuscript_id": 101, "version_id": 1},
        {"manuscript_id": 999999, "version_id": 42}
      ]}'
cat /tmp/phash_409.json; echo

echo "== inventory: shared-image manuscript groups, cap hamming distance 2 =="
curl -sS -X POST "$BASE/inventory" \
  -H 'Content-Type: application/json' \
  -d '{"max_distance": 2}'; echo

echo "== inventory with cap 0 (exact-hash sharing only) =="
curl -sS -X POST "$BASE/inventory" \
  -H 'Content-Type: application/json' \
  -d '{"max_distance": 0}'; echo
