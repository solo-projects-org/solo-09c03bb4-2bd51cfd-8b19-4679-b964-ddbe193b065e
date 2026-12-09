// SPDX-License-Identifier: MIT
// phash_engine.h — 64-bit perceptual-hash duplicate lookup engine.
//
// Two native retrieval routes share one immutable snapshot:
//   * route "ref"     : literal per-query exhaustive scan (reference)
//   * route "engine"  : batched accelerated scan (AVX2 POPCNT when available,
//                       scalar POPCNT fallback), same grouped top-k semantics.
//
// Grouped top-k semantics (one slot per manuscript id):
//   for every manuscript keep only its closest in-library version (smallest
//   version id on tie); groups are ordered by (distance asc, manuscript id asc);
//   return at most k groups.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace phash {

struct Version {
    uint64_t hash;
    uint32_t manuscript_id;
    uint32_t version_id;
};

struct Candidate {
    uint32_t manuscript_id;
    uint32_t version_id;
    int      distance;
};

struct Metrics {
    uint64_t peak_scratch_bytes = 0;  // high-water mark of route scratch memory
};

// Immutable, thread-safe in-library snapshot. Copying a Snapshot shares the
// underlying arrays (RCU style); delisting builds a new snapshot and atomically
// swaps the active one while in-flight searches keep their copy.
//
// Storage is structure-of-arrays: hashes live in one contiguous array so the
// AVX2 kernel can issue wide loads directly, while manuscript/version ids sit
// in parallel arrays.
class Snapshot {
public:
    Snapshot() = default;
    explicit Snapshot(std::vector<Version> versions);

    std::size_t size() const noexcept { return size_; }
    const uint64_t* hashes() const noexcept { return hashes_; }
    const uint32_t* manuscript_ids() const noexcept { return manuscripts_; }
    const uint32_t* version_ids() const noexcept { return version_ids_; }
    std::size_t shared_users() const noexcept;

    // True if (manuscript_id, version_id) is present in this snapshot.
    bool contains(uint32_t manuscript_id, uint32_t version_id) const;

private:
    struct Holder;
    std::shared_ptr<Holder> holder_;
    const uint64_t* hashes_ = nullptr;
    const uint32_t* manuscripts_ = nullptr;
    const uint32_t* version_ids_ = nullptr;
    std::size_t    size_ = 0;
};

// Build a snapshot from unsorted input; internally sorted by manuscript then
// version so both routes see identical ordering.
Snapshot build_snapshot(std::vector<Version> versions);

// Build a new snapshot dropping exactly the given (manuscript_id, version_id)
// pairs. Returns false and leaves `out` untouched when any pair is unknown.
bool delist(const Snapshot& current,
            const std::vector<std::pair<uint32_t, uint32_t>>& targets,
            Snapshot& out);

// Route 1: literal exhaustive reference. One query at a time, scans every
// in-library version, keeps per-manuscript best, sorts groups at the end.
std::vector<Candidate> search_ref(const Snapshot& snap, uint64_t query_hash,
                                  std::uint32_t k, Metrics* metrics = nullptr);

// Route 2: accelerated engine. Batched query processing with a fused
// popcount/min-heap kernel; identical results to search_ref. The batch entry
// points keep one reusable scratch arena and record its high-water mark.
std::vector<Candidate> search_engine(const Snapshot& snap, uint64_t query_hash,
                                     std::uint32_t k, Metrics* metrics = nullptr);

struct BatchResult {
    std::vector<std::vector<Candidate>> per_query;
    Metrics metrics;
};

BatchResult search_batch_ref(const Snapshot& snap,
                             const uint64_t* hashes, std::size_t n,
                             std::uint32_t k);

BatchResult search_batch_engine(const Snapshot& snap,
                                const uint64_t* hashes, std::size_t n,
                                std::uint32_t k);

// Test/portability entry: force the AVX2 kernel on (true) or the scalar
// POPCNT fallback (false), bypassing runtime CPUID dispatch. Used to prove
// the fallback path returns identical results on AVX2-capable machines.
BatchResult search_batch_engine_forced(const Snapshot& snap,
                                       const uint64_t* hashes, std::size_t n,
                                       std::uint32_t k, bool use_avx2);

// Runtime CPU dispatch info (for the report).
bool cpu_has_avx2() noexcept;
bool cpu_has_popcnt() noexcept;

}  // namespace phash
