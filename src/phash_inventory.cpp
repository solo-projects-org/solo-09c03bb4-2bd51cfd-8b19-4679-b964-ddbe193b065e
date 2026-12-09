// SPDX-License-Identifier: MIT
#include "phash_inventory.h"

#include <algorithm>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace phash {

namespace {

// ---------------------------------------------------------------------------
// Memory high-water mark for the grouping index and all working scratch.
// The immutable snapshot itself is NOT counted (it is the shared library body,
// not grouping scratch).
// ---------------------------------------------------------------------------
class Meter {
public:
    explicit Meter(Metrics* m) : metrics_(m), peak_(0) {}
    void note(std::size_t bytes) { peak_ = std::max(peak_, bytes); }
    ~Meter() { if (metrics_) metrics_->peak_scratch_bytes = peak_; }
private:
    Metrics*    metrics_;
    std::size_t peak_;
};

inline int hamming64(uint64_t a, uint64_t b) {
#if defined(__x86_64__) || defined(_M_X64)
    return static_cast<int>(__builtin_popcountll(a ^ b));
#else
    uint64_t x = a ^ b;
    x = x - ((x >> 1) & 0x5555555555555555ULL);
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return static_cast<int>((x * 0x0101010101010101ULL) >> 56);
#endif
}

// Dense disjoint-set union over mapped manuscript indices [0, node_count).
class DSU {
public:
    explicit DSU(std::size_t n)
        : parent_(n), size_(n, 1) {
        std::iota(parent_.begin(), parent_.end(), std::size_t{0});
    }
    std::size_t find(std::size_t x) {
        std::size_t r = x;
        while (parent_[r] != r) r = parent_[r];
        while (parent_[x] != x) {
            std::size_t nxt = parent_[x];
            parent_[x] = r;
            x = nxt;
        }
        return r;
    }
    bool unite(std::size_t a, std::size_t b) {
        a = find(a);
        b = find(b);
        if (a == b) return false;
        if (size_[a] < size_[b]) std::swap(a, b);
        parent_[b] = a;
        size_[a] += size_[b];
        return true;
    }
private:
    std::vector<std::size_t> parent_;
    std::vector<uint32_t>    size_;
};

// 16-byte chunk index entry. The version id is not stored: the snapshot row
// index recovers it from the snapshot's version array when an edge is written.
struct ChunkEntry {
    uint64_t hash;
    uint32_t key;
    uint32_t row;  // position in the snapshot's SoA arrays
};

struct ChunkPart {
    int shift;
    uint64_t mask;
};

// Three partitions cover thresholds 0, 1 and 2 exactly. Any pair of 64-bit
// hashes differing in <= 2 bits differs on at most two of the three chunks, so
// at least one chunk is identical. Threshold 0 reuses the same indexes.
constexpr ChunkPart kParts[3] = {
    {0,  (1ULL << 21) - 1},
    {21, (1ULL << 21) - 1},
    {42, (1ULL << 22) - 1},
};

inline uint32_t chunk_of(uint64_t hash, const ChunkPart& p) {
    return static_cast<uint32_t>((hash >> p.shift) & p.mask);
}

// Open-addressing edge map keyed by the packed unordered node pair
// (lo << 32 | hi), holding the closest qualifying version pair. Memory grows
// linearly with the number of distinct manuscript pairs (not node_count^2).
struct EdgeSlot {
    uint64_t key;       // packed node pair; kEmptyKey marks a free slot
    uint32_t version_a;  // version id on the lower-node side
    uint32_t version_b;  // version id on the higher-node side
    uint8_t  distance;   // 0..2
    uint8_t  pad[3];
};
constexpr uint64_t kEmptyKey = UINT64_MAX;

inline uint64_t mix64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

class EdgeMap {
public:
    explicit EdgeMap(std::size_t expected) {
        // Power-of-two capacity keeping the load factor under ~0.6.
        std::size_t cap = 1024;
        while (cap < expected * 5 / 3) cap <<= 1;
        slots_.resize(cap, EdgeSlot{kEmptyKey, 0, 0, 0, {0, 0, 0}});
        mask_ = cap - 1;
    }

    // Insert/keep the closest pair for the node pair (lo < hi). On equal
    // distance the smaller (version_a, version_b) wins, making the edge
    // payload deterministic.
    void upsert(uint32_t lo, uint32_t hi, uint32_t v_lo, uint32_t v_hi,
                int distance) {
        const uint64_t key = (static_cast<uint64_t>(lo) << 32) | hi;
        std::size_t pos = mix64(key) & mask_;
        while (true) {
            EdgeSlot& s = slots_[pos];
            if (s.key == kEmptyKey) {
                s.key = key;
                s.version_a = v_lo;
                s.version_b = v_hi;
                s.distance = static_cast<uint8_t>(distance);
                ++size_;
                if (size_ * 5 / 3 > slots_.size()) rehash();
                return;
            }
            if (s.key == key) {
                if (distance < s.distance ||
                    (distance == s.distance &&
                     (v_lo < s.version_a ||
                      (v_lo == s.version_a && v_hi < s.version_b)))) {
                    s.version_a = v_lo;
                    s.version_b = v_hi;
                    s.distance = static_cast<uint8_t>(distance);
                }
                return;
            }
            pos = (pos + 1) & mask_;
        }
    }

    std::size_t size() const noexcept { return size_; }
    std::size_t capacity_bytes() const noexcept {
        return slots_.capacity() * sizeof(EdgeSlot);
    }

    // Drain every occupied slot into a consumer callback.
    template <typename Fn>
    void for_each(Fn&& fn) const {
        for (const EdgeSlot& s : slots_)
            if (s.key != kEmptyKey) fn(s);
    }

private:
    void rehash() {
        std::vector<EdgeSlot> old = std::move(slots_);
        slots_.assign(old.size() * 2,
                      EdgeSlot{kEmptyKey, 0, 0, 0, {0, 0, 0}});
        mask_ = slots_.size() - 1;
        for (const EdgeSlot& s : old) {
            if (s.key == kEmptyKey) continue;
            std::size_t pos = mix64(s.key) & mask_;
            while (slots_[pos].key != kEmptyKey) pos = (pos + 1) & mask_;
            slots_[pos] = s;
        }
    }

    std::vector<EdgeSlot> slots_;
    std::size_t mask_ = 0;
    std::size_t size_ = 0;
};

struct EdgeOrder {
    bool operator()(const InventoryEdge& a, const InventoryEdge& b) const {
        if (a.distance != b.distance) return a.distance < b.distance;
        if (a.manuscript_a != b.manuscript_a)
            return a.manuscript_a < b.manuscript_a;
        return a.manuscript_b < b.manuscript_b;
    }
};

}  // namespace

InventoryResult inventory(const Snapshot& snap, int max_distance) {
    if (max_distance < 0 || max_distance > 2)
        throw std::invalid_argument(
            "inventory max_distance must be between 0 and 2");

    InventoryResult result;
    Meter meter(&result.metrics);
    const std::size_t n = snap.size();
    if (n == 0) return result;

    const uint64_t* hashes = snap.hashes();
    const uint32_t* ms = snap.manuscript_ids();
    const uint32_t* vs = snap.version_ids();

    // -----------------------------------------------------------------------
    // 1. Dense ascending node indices for manuscripts (sorted runs).
    // -----------------------------------------------------------------------
    std::vector<uint32_t> node_manuscript;
    node_manuscript.reserve(n / 4 + 1);
    std::vector<uint32_t> node_of_position(n);
    uint32_t cur_node = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (i == 0 || ms[i] != ms[i - 1]) {
            node_manuscript.push_back(ms[i]);
            if (i != 0) ++cur_node;
        }
        node_of_position[i] = cur_node;
    }
    const std::size_t node_count = node_manuscript.size();
    result.node_count = node_count;

    // Expected distinct pairs is at most the number of cross-manuscript
    // candidate encounters; n/4 is a safe starting capacity that avoids early
    // rehashing on typical libraries while staying small for sparse ones.
    EdgeMap edge_map(n / 4 + 16);

    // -----------------------------------------------------------------------
    // 2. Build each sorted chunk index, enumerate its candidate pairs straight
    //    into the edge map, then release it. Only one index (16 bytes/row) is
    //    resident at a time; no separate raw-pair list is retained.
    // -----------------------------------------------------------------------
    std::vector<ChunkEntry> entries;
    entries.resize(n);
    for (int p = 0; p < 3; ++p) {
        for (std::size_t i = 0; i < n; ++i) {
            entries[i] = ChunkEntry{hashes[i],
                                    chunk_of(hashes[i], kParts[p]),
                                    static_cast<uint32_t>(i)};
        }
        std::sort(entries.begin(), entries.end(),
                  [](const ChunkEntry& a, const ChunkEntry& b) {
                      if (a.key != b.key) return a.key < b.key;
                      return a.row < b.row;
                  });
        meter.note(edge_map.capacity_bytes() +
                   entries.capacity() * sizeof(ChunkEntry) +
                   node_of_position.capacity() * sizeof(uint32_t) +
                   node_manuscript.capacity() * sizeof(uint32_t));

        std::size_t i = 0;
        while (i < n) {
            std::size_t j = i + 1;
            while (j < n && entries[j].key == entries[i].key) ++j;
            // Bucket [i, j): hashes identical on this chunk.
            for (std::size_t a = i; a < j; ++a) {
                const uint32_t na = node_of_position[entries[a].row];
                for (std::size_t b = a + 1; b < j; ++b) {
                    const uint32_t nb = node_of_position[entries[b].row];
                    if (na == nb) continue;  // same manuscript: not graph edge
                    const int d = hamming64(entries[a].hash, entries[b].hash);
                    if (d > max_distance) continue;
                    const uint32_t lo = std::min(na, nb);
                    const uint32_t hi = std::max(na, nb);
                    const uint32_t v_lo = vs[entries[lo == na ? a : b].row];
                    const uint32_t v_hi = vs[entries[hi == nb ? b : a].row];
                    edge_map.upsert(lo, hi, v_lo, v_hi, d);
                }
            }
            i = j;
        }
    }
    entries.clear();
    entries.shrink_to_fit();
    node_of_position.clear();
    node_of_position.shrink_to_fit();
    result.edge_count = edge_map.size();

    // -----------------------------------------------------------------------
    // 3. Materialize the compact edge list and release the map.
    // -----------------------------------------------------------------------
    std::vector<InventoryEdge> edges;
    edges.reserve(edge_map.size());
    edge_map.for_each([&](const EdgeSlot& s) {
        const uint32_t lo = static_cast<uint32_t>(s.key >> 32);
        const uint32_t hi = static_cast<uint32_t>(s.key & 0xFFFFFFFFu);
        edges.push_back(InventoryEdge{
            node_manuscript[lo], node_manuscript[hi],
            s.version_a, s.version_b, static_cast<int>(s.distance)});
    });
    const std::size_t map_bytes = edge_map.capacity_bytes();
    meter.note(map_bytes + edges.capacity() * sizeof(InventoryEdge));
    edge_map = EdgeMap(1);  // release the hash table storage

    // -----------------------------------------------------------------------
    // 4. Kruskal over (distance, manuscript_a, manuscript_b). One DSU pass
    //    yields the connected components (transitive adjacency) and each
    //    component's minimum spanning tree; the total order makes equal-weight
    //    choices deterministic.
    // -----------------------------------------------------------------------
    std::sort(edges.begin(), edges.end(), EdgeOrder());
    DSU dsu(node_count);
    struct MstPick {
        std::size_t   node_a;
        std::size_t   node_b;
        InventoryEdge edge;
    };
    std::vector<MstPick> mst;
    mst.reserve(node_count);
    // node_manuscript is strictly ascending and dense in practice; a reverse
    // map keeps edge -> node resolution O(1).
    std::unordered_map<uint32_t, uint32_t> node_by_manuscript;
    node_by_manuscript.reserve(node_count * 2);
    for (uint32_t x = 0; x < node_count; ++x)
        node_by_manuscript.emplace(node_manuscript[x], x);
    for (const InventoryEdge& e : edges) {
        const std::size_t na = node_by_manuscript[e.manuscript_a];
        const std::size_t nb = node_by_manuscript[e.manuscript_b];
        if (dsu.unite(na, nb)) mst.push_back(MstPick{na, nb, e});
    }
    node_by_manuscript = {};

    // -----------------------------------------------------------------------
    // 5. Collect components with >= 2 members; singletons are not reported.
    // -----------------------------------------------------------------------
    std::vector<std::size_t> root_of(node_count);
    std::vector<std::vector<uint32_t>> members(node_count);
    for (std::size_t x = 0; x < node_count; ++x) {
        const std::size_t r = dsu.find(x);
        root_of[x] = r;
        members[r].push_back(node_manuscript[x]);  // ascending node order
    }
    std::vector<std::vector<InventoryEdge>> tree_by_root(node_count);
    for (const MstPick& pick : mst)
        tree_by_root[root_of[pick.node_a]].push_back(pick.edge);
    meter.note(edges.capacity() * sizeof(InventoryEdge) +
               mst.capacity() * sizeof(MstPick) +
               node_count * (sizeof(std::size_t) +
                             2 * sizeof(std::vector<void*>)));

    for (std::size_t r = 0; r < node_count; ++r) {
        if (members[r].size() < 2) continue;
        InventoryGroup group;
        group.manuscripts = std::move(members[r]);
        group.tree = std::move(tree_by_root[r]);
        std::sort(group.tree.begin(), group.tree.end(), EdgeOrder());
        result.groups.push_back(std::move(group));
    }
    std::sort(result.groups.begin(), result.groups.end(),
              [](const InventoryGroup& a, const InventoryGroup& b) {
                  return a.manuscripts.front() < b.manuscripts.front();
              });
    return result;
}

}  // namespace phash
