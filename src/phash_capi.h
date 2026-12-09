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

// Opaque inventory result. Allocated by phash_inventory_run and released with
// phash_inventory_destroy; valid until destroyed even if the store snapshot
// changes (the run pins its own immutable snapshot).
typedef struct PhashInventory PhashInventory;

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

// Image-library inventory. Pins the snapshot active at call time, builds the
// connected-component grouping (transitive adjacency) for pairs whose closest
// version distance is <= max_distance (0..2), and returns one MST per group
// with >= 2 manuscripts. Returns NULL on an invalid threshold.
PhashInventory* phash_inventory_run(const PhashStore* store,
                                    int max_distance,
                                    uint64_t* peak_scratch_bytes);
void phash_inventory_destroy(PhashInventory* inv);

// Whole-run counters.
size_t phash_inventory_node_count(const PhashInventory* inv);
size_t phash_inventory_edge_count(const PhashInventory* inv);
size_t phash_inventory_group_count(const PhashInventory* inv);

// Group accessors. Group manuscripts are written into manuscripts_out (caller
// sized via phash_inventory_group_size); tree edges into edges_out sized via
// phash_inventory_group_tree_size.
size_t phash_inventory_group_size(const PhashInventory* inv, size_t group);
size_t phash_inventory_group_tree_size(const PhashInventory* inv,
                                       size_t group);
void phash_inventory_group_manuscripts(const PhashInventory* inv,
                                       size_t group, uint32_t* manuscripts_out);
typedef struct {
    uint32_t manuscript_a;
    uint32_t manuscript_b;
    uint32_t version_a;
    uint32_t version_b;
    int32_t  distance;
} PhashInventoryEdge;
void phash_inventory_group_tree(const PhashInventory* inv, size_t group,
                                PhashInventoryEdge* edges_out);

#ifdef __cplusplus
}
#endif
#endif
