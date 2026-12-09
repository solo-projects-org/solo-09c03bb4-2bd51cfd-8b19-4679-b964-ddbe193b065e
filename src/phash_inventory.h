// SPDX-License-Identifier: MIT
// phash_inventory.h — image-library inventory: group old manuscripts that may
// share in-library images, plus the minimum spanning connections per group.
//
// Graph model (for a request-time Hamming threshold max_distance in 0..2):
//   * every manuscript that owns at least one version in the pinned snapshot
//     is a node;
//   * manuscripts A and B are adjacent when AT LEAST ONE pair of their
//     in-library versions hashes differ in <= max_distance bits; the edge
//     weight is the smallest such pair distance (the closest version pair);
//   * transitive adjacency defines a connected component (a "group").
//
// Only components with two or more manuscripts are reported. For each such
// component the inventory returns a minimum spanning tree: the fewest edges
// that connect every member, choosing the minimum total distance when several
// spanning trees exist. Every tree edge names the manuscript ids, the two
// version ids realizing the closest pair, and their distance.
//
// Neighbour retrieval is exact (no approximation): a 64-bit hash is split into
// three chunks of 21/21/22 bits. Two hashes at Hamming distance <= 2 can differ
// in at most two chunks, so at least one chunk stays identical. Three sorted
// chunk indexes therefore enumerate every qualifying pair.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "phash_engine.h"

namespace phash {

struct InventoryEdge {
    uint32_t manuscript_a;
    uint32_t manuscript_b;
    uint32_t version_a;  // version of manuscript_a in the closest pair
    uint32_t version_b;  // version of manuscript_b in the closest pair
    int      distance;   // Hamming distance of that pair (edge weight)
};

struct InventoryGroup {
    std::vector<uint32_t>     manuscripts;  // ascending manuscript ids
    std::vector<InventoryEdge> tree;        // MST edges, deterministic order
};

struct InventoryResult {
    std::vector<InventoryGroup> groups;     // ascending by first manuscript id
    std::size_t node_count = 0;             // manuscripts present in snapshot
    std::size_t edge_count = 0;             // distinct adjacency edges built
    Metrics     metrics;                    // grouping index + scratch HWM
};

// Run an inventory against an immutable snapshot. max_distance must be 0..2.
// Throws std::invalid_argument for an unsupported threshold.
InventoryResult inventory(const Snapshot& snap, int max_distance);

}  // namespace phash
