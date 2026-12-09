// SPDX-License-Identifier: MIT
#include "phash_capi.h"
#include "phash_engine.h"
#include "phash_inventory.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

using phash::Candidate;
using phash::InventoryResult;
using phash::Snapshot;
using phash::Version;

struct PhashStore {
    mutable std::mutex                    mu;
    Snapshot                              active;      // guarded by mu
    mutable std::unordered_map<const void*, Snapshot> pins;  // guarded by mu
};

// Owns the immutable snapshot the run pinned plus its fully materialized
// result, so answers stay valid regardless of later delist swaps.
struct PhashInventory {
    Snapshot        pinned;
    InventoryResult result;
};

namespace {

inline Version to_version(const PhashVersion& v) {
    return Version{v.hash, v.manuscript_id, v.version_id};
}

int run_batch(const Snapshot& snap, const uint64_t* hashes, std::size_t n,
              uint32_t k, int route, PhashCandidate* out,
              std::size_t out_capacity, uint32_t* real_count,
              uint64_t* peak_scratch) {
    if (!hashes || !out || !real_count || k == 0) return 2;
    if (out_capacity < static_cast<std::size_t>(n) * k) return 3;

    phash::BatchResult res = route == 0
        ? phash::search_batch_ref(snap, hashes, n, k)
        : phash::search_batch_engine(snap, hashes, n, k);

    for (std::size_t q = 0; q < n; ++q) {
        const auto& row = res.per_query[q];
        real_count[q] = static_cast<uint32_t>(row.size());
        for (std::size_t j = 0; j < row.size(); ++j) {
            const Candidate& c = row[j];
            PhashCandidate& dst = out[q * k + j];
            dst.manuscript_id = c.manuscript_id;
            dst.version_id = c.version_id;
            dst.distance = c.distance;
        }
        // Zero-pad unused slots.
        for (std::size_t j = row.size(); j < k; ++j) {
            out[q * k + j] = PhashCandidate{0, 0, 0};
        }
    }
    if (peak_scratch) *peak_scratch = res.metrics.peak_scratch_bytes;
    return 0;
}

}  // namespace

extern "C" {

PhashStore* phash_store_create(const PhashVersion* versions, size_t n) {
    auto* store = new PhashStore();
    std::vector<Version> vec;
    vec.reserve(n);
    for (std::size_t i = 0; i < n; ++i) vec.push_back(to_version(versions[i]));
    store->active = phash::build_snapshot(std::move(vec));
    return store;
}

void phash_store_destroy(PhashStore* store) { delete store; }

size_t phash_store_size(const PhashStore* store) {
    std::lock_guard<std::mutex> lock(store->mu);
    return store->active.size();
}

int phash_store_contains(const PhashStore* store, uint32_t manuscript_id,
                         uint32_t version_id) {
    std::lock_guard<std::mutex> lock(store->mu);
    return store->active.contains(manuscript_id, version_id) ? 1 : 0;
}

int phash_store_cpu_avx2(void) { return phash::cpu_has_avx2() ? 1 : 0; }
int phash_store_cpu_popcnt(void) { return phash::cpu_has_popcnt() ? 1 : 0; }

int phash_search_batch(const PhashStore* store, const uint64_t* hashes,
                       size_t n, uint32_t k, int route,
                       PhashCandidate* out, size_t out_capacity,
                       uint32_t* real_count, uint64_t* peak_scratch) {
    if (route != 0 && route != 1) return 4;
    // Copy the shared snapshot handle under the lock; the search itself runs
    // lock-free against the immutable data.
    Snapshot snap;
    {
        std::lock_guard<std::mutex> lock(store->mu);
        snap = store->active;
    }
    return run_batch(snap, hashes, n, k, route, out, out_capacity, real_count,
                     peak_scratch);
}

int phash_delist(PhashStore* store, const PhashVersion* targets, size_t n,
                 size_t* new_size) {
    if (!targets || n == 0) return 2;
    std::vector<std::pair<uint32_t, uint32_t>> t;
    t.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
        t.emplace_back(targets[i].manuscript_id, targets[i].version_id);

    std::lock_guard<std::mutex> lock(store->mu);
    Snapshot next;
    if (!phash::delist(store->active, t, next)) return 1;  // whole batch back
    store->active = std::move(next);                        // atomic swap
    if (new_size) *new_size = store->active.size();
    return 0;
}

const void* phash_snapshot_pin(const PhashStore* store) {
    std::lock_guard<std::mutex> lock(store->mu);
    const void* key = static_cast<const void*>(store->active.hashes());
    // First pin copies the shared handle; repeated pins reuse the entry.
    store->pins.emplace(key, store->active);
    return key;
}

int phash_search_pinned(const PhashStore* store, const void* pin,
                        const uint64_t* hashes, size_t n, uint32_t k,
                        int route, PhashCandidate* out, size_t out_capacity,
                        uint32_t* real_count) {
    if (route != 0 && route != 1) return 4;
    Snapshot snap;
    {
        std::lock_guard<std::mutex> lock(store->mu);
        auto it = store->pins.find(pin);
        if (it == store->pins.end()) return 5;
        snap = it->second;
    }
    return run_batch(snap, hashes, n, k, route, out, out_capacity, real_count,
                     nullptr);
}

void phash_snapshot_unpin(const PhashStore* store, const void* pin) {
    std::lock_guard<std::mutex> lock(store->mu);
    store->pins.erase(pin);
}

PhashInventory* phash_inventory_run(const PhashStore* store,
                                    int max_distance,
                                    uint64_t* peak_scratch_bytes) {
    if (max_distance < 0 || max_distance > 2) return nullptr;
    auto* inv = new PhashInventory();
    {
        // Pin the snapshot active when the request starts; concurrent delists
        // swap a new snapshot but this run keeps its own shared handle.
        std::lock_guard<std::mutex> lock(store->mu);
        inv->pinned = store->active;
    }
    try {
        inv->result = phash::inventory(inv->pinned, max_distance);
    } catch (...) {
        delete inv;
        return nullptr;
    }
    if (peak_scratch_bytes)
        *peak_scratch_bytes = inv->result.metrics.peak_scratch_bytes;
    return inv;
}

void phash_inventory_destroy(PhashInventory* inv) { delete inv; }

size_t phash_inventory_node_count(const PhashInventory* inv) {
    return inv->result.node_count;
}

size_t phash_inventory_edge_count(const PhashInventory* inv) {
    return inv->result.edge_count;
}

size_t phash_inventory_group_count(const PhashInventory* inv) {
    return inv->result.groups.size();
}

size_t phash_inventory_group_size(const PhashInventory* inv, size_t group) {
    if (group >= inv->result.groups.size()) return 0;
    return inv->result.groups[group].manuscripts.size();
}

size_t phash_inventory_group_tree_size(const PhashInventory* inv,
                                       size_t group) {
    if (group >= inv->result.groups.size()) return 0;
    return inv->result.groups[group].tree.size();
}

void phash_inventory_group_manuscripts(const PhashInventory* inv,
                                       size_t group, uint32_t* manuscripts_out) {
    const auto& g = inv->result.groups[group];
    for (std::size_t i = 0; i < g.manuscripts.size(); ++i)
        manuscripts_out[i] = g.manuscripts[i];
}

void phash_inventory_group_tree(const PhashInventory* inv, size_t group,
                                PhashInventoryEdge* edges_out) {
    const auto& g = inv->result.groups[group];
    for (std::size_t i = 0; i < g.tree.size(); ++i) {
        const auto& e = g.tree[i];
        edges_out[i] = PhashInventoryEdge{
            e.manuscript_a, e.manuscript_b, e.version_a, e.version_b,
            e.distance};
    }
}

}  // extern "C"
