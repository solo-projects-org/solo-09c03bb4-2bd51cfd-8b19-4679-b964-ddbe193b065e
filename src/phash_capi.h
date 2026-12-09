// SPDX-License-Identifier: MIT
// phash_capi.h — C ABI for the phash engine (consumed via ctypes).
#ifndef PHASH_CAPI_H
#define PHASH_CAPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PhashStore PhashStore;

typedef struct {
    uint32_t manuscript_id;
    uint32_t version_id;
    int32_t  distance;
} PhashCandidate;

typedef struct {
    uint32_t manuscript_id;
    uint32_t version_id;
    uint64_t hash;
} PhashVersion;

// Create / destroy an in-memory store seeded with the given library versions.
PhashStore* phash_store_create(const PhashVersion* versions, size_t n);
void        phash_store_destroy(PhashStore* store);

size_t phash_store_size(const PhashStore* store);
int    phash_store_contains(const PhashStore* store, uint32_t manuscript_id,
                            uint32_t version_id);
int    phash_store_cpu_avx2(void);
int    phash_store_cpu_popcnt(void);

// Batch search.
//   hashes       : n query hashes
//   k            : candidate count per query (one slot per manuscript)
//   route        : 0 = exhaustive reference, 1 = accelerated engine
//   out          : caller-owned flat array, n*k PhashCandidate slots; rows with
//                  fewer than k hits are zero-padded and real_count tells the
//                  true length of each row
//   real_count   : n entries
//   peak_scratch : high-water mark of route scratch memory in bytes
// Returns 0 on success, non-zero on bad arguments.
int phash_search_batch(const PhashStore* store, const uint64_t* hashes,
                       size_t n, uint32_t k, int route,
                       PhashCandidate* out, size_t out_capacity,
                       uint32_t* real_count, uint64_t* peak_scratch);

// Atomic batch delist. All (manuscript_id, version_id) pairs must exist in the
// CURRENT snapshot, otherwise nothing changes and 1 is returned ("whole batch
// returned"). On success the active snapshot is swapped and 0 is returned.
int phash_delist(PhashStore* store, const PhashVersion* targets, size_t n,
                 size_t* new_size);

// Snapshot isolation helpers for tests:
//   pin   increments an internal keep-alive counter and returns an opaque
//         snapshot id (the currently active snapshot at call time);
//   search_pinned runs a batch against that exact snapshot even after delists;
//   unpin releases it.
const void* phash_snapshot_pin(const PhashStore* store);
int phash_search_pinned(const PhashStore* store, const void* pin,
                        const uint64_t* hashes, size_t n, uint32_t k,
                        int route, PhashCandidate* out, size_t out_capacity,
                        uint32_t* real_count);
void phash_snapshot_unpin(const PhashStore* store, const void* pin);

#ifdef __cplusplus
}
#endif
#endif
