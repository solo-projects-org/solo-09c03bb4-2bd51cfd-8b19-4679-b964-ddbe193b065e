// SPDX-License-Identifier: MIT
#include "phash_engine.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace phash {

#if defined(__x86_64__) || defined(_M_X64)
namespace {
struct CpuFeatures {
    bool popcnt = false;
    bool avx2 = false;
    CpuFeatures() {
        unsigned int eax, ebx, ecx, edx;
        if (__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
            popcnt = (ecx & (1u << 23)) != 0;  // POPCNT
        }
        if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
            avx2 = (ebx & (1u << 5)) != 0;    // AVX2
        }
    }
};
const CpuFeatures& cpu() {
    static const CpuFeatures f;
    return f;
}
}  // namespace

bool cpu_has_avx2() noexcept { return cpu().avx2; }
bool cpu_has_popcnt() noexcept { return cpu().popcnt; }
#else
bool cpu_has_avx2() noexcept { return false; }
bool cpu_has_popcnt() noexcept { return false; }
#endif

// ---------------------------------------------------------------------------
// Snapshot: immutable SoA holder shared via shared_ptr (RCU)
// ---------------------------------------------------------------------------
struct Snapshot::Holder {
    std::vector<uint64_t> hashes;
    std::vector<uint32_t> manuscripts;
    std::vector<uint32_t> versions;
    // Sorted (manuscript_id, version_id) pairs for O(log n) existence checks
    // used by delist validation.
    std::vector<std::pair<uint32_t, uint32_t>> id_index;
};

Snapshot::Snapshot(std::vector<Version> input) {
    std::sort(input.begin(), input.end(), [](const Version& a, const Version& b) {
        if (a.manuscript_id != b.manuscript_id)
            return a.manuscript_id < b.manuscript_id;
        return a.version_id < b.version_id;
    });
    holder_ = std::make_shared<Holder>();
    const std::size_t n = input.size();
    holder_->hashes.resize(n);
    holder_->manuscripts.resize(n);
    holder_->versions.resize(n);
    holder_->id_index.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        holder_->hashes[i] = input[i].hash;
        holder_->manuscripts[i] = input[i].manuscript_id;
        holder_->versions[i] = input[i].version_id;
        holder_->id_index.emplace_back(input[i].manuscript_id,
                                       input[i].version_id);
    }
    hashes_ = holder_->hashes.data();
    manuscripts_ = holder_->manuscripts.data();
    version_ids_ = holder_->versions.data();
    size_ = n;
}

std::size_t Snapshot::shared_users() const noexcept {
    return holder_ ? holder_.use_count() : 0;
}

bool Snapshot::contains(uint32_t manuscript_id, uint32_t version_id) const {
    if (!holder_) return false;
    const auto key = std::make_pair(manuscript_id, version_id);
    return std::binary_search(holder_->id_index.begin(),
                              holder_->id_index.end(), key);
}

Snapshot build_snapshot(std::vector<Version> versions) {
    return Snapshot(std::move(versions));
}

// ---------------------------------------------------------------------------
// Delist: validate first (all-or-nothing), then build one new immutable
// snapshot. The active snapshot is swapped by the caller only on success.
// ---------------------------------------------------------------------------
bool delist(const Snapshot& current,
            const std::vector<std::pair<uint32_t, uint32_t>>& targets,
            Snapshot& out) {
    if (targets.empty()) return false;
    for (const auto& kv : targets) {
        if (!current.contains(kv.first, kv.second))
            return false;  // unknown version -> whole batch returned
    }
    std::vector<std::pair<uint32_t, uint32_t>> sorted_targets = targets;
    std::sort(sorted_targets.begin(), sorted_targets.end());
    sorted_targets.erase(
        std::unique(sorted_targets.begin(), sorted_targets.end()),
        sorted_targets.end());

    std::vector<Version> kept;
    kept.reserve(current.size());
    std::size_t ti = 0;
    for (std::size_t i = 0; i < current.size(); ++i) {
        const auto key = std::make_pair(current.manuscript_ids()[i],
                                        current.version_ids()[i]);
        while (ti < sorted_targets.size() && sorted_targets[ti] < key) ++ti;
        if (ti < sorted_targets.size() && sorted_targets[ti] == key) continue;
        kept.push_back(Version{current.hashes()[i], key.first, key.second});
    }
    out = build_snapshot(std::move(kept));
    return true;
}

namespace {

// Per-manuscript best slot.
struct BestSlot {
    uint32_t version_id = 0;
    int      distance   = std::numeric_limits<int>::max();
};

// Keep the closer version; on equal distance keep the smaller version id.
inline void update_best(BestSlot& slot, uint32_t version_id, int distance) {
    if (distance < slot.distance ||
        (distance == slot.distance && version_id < slot.version_id)) {
        slot.distance = distance;
        slot.version_id = version_id;
    }
}

// Bounded heap of the k best groups. The heap FRONT is the WORST kept group
// (largest distance; on tie largest manuscript id). HeapWorse orders "smaller"
// elements first so push_heap leaves the greatest (= worst) at the front.
struct HeapEntry {
    uint32_t manuscript_id;
    int      distance;
};
struct HeapWorse {
    bool operator()(const HeapEntry& a, const HeapEntry& b) const {
        if (a.distance != b.distance) return a.distance < b.distance;
        return a.manuscript_id < b.manuscript_id;
    }
};

// True when group a ranks worse than group b.
inline bool group_worse(const HeapEntry& a, const HeapEntry& b) {
    if (a.distance != b.distance) return a.distance > b.distance;
    return a.manuscript_id > b.manuscript_id;
}

inline int hamming64_scalar(uint64_t a, uint64_t b) {
#if defined(__x86_64__) || defined(_M_X64)
    return static_cast<int>(__builtin_popcountll(a ^ b));  // POPCNT at runtime
#else
    uint64_t x = a ^ b;
    x = x - ((x >> 1) & 0x5555555555555555ULL);
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return static_cast<int>((x * 0x0101010101010101ULL) >> 56);
#endif
}

// Scratch-watermark meter: records the high-water mark of route scratch bytes.
class ScratchMeter {
public:
    explicit ScratchMeter(Metrics* m) : metrics_(m), peak_(0) {}
    void note(std::size_t bytes) { peak_ = std::max(peak_, bytes); }
    ~ScratchMeter() {
        if (metrics_) metrics_->peak_scratch_bytes = peak_;
    }
private:
    Metrics* metrics_;
    uint64_t peak_;
};

std::vector<Candidate> finalize_groups(
    const std::vector<std::pair<uint32_t, BestSlot>>& groups, uint32_t k) {
    std::vector<Candidate> out;
    out.reserve(std::min<std::size_t>(k, groups.size()));
    for (const auto& g : groups) {
        out.push_back(Candidate{g.first, g.second.version_id,
                                g.second.distance});
    }
    std::sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) {
        if (a.distance != b.distance) return a.distance < b.distance;
        return a.manuscript_id < b.manuscript_id;
    });
    if (out.size() > k) out.resize(k);
    return out;
}

uint32_t max_manuscript_id(const Snapshot& snap) {
    uint32_t mx = 0;
    const uint32_t* ms = snap.manuscript_ids();
    for (std::size_t i = 0; i < snap.size(); ++i)
        mx = std::max(mx, ms[i]);
    return mx;
}

#if defined(__x86_64__) || defined(_M_X64)
// Four 64-bit Hamming distances in one AVX2 pipeline (vpshufb nibble lookup +
// vpsadbw byte sums). Exact integer results, no approximation. `lib` must
// point at four contiguous hashes, which the SoA snapshot guarantees.
__attribute__((target("avx2"))) inline void
hamming4_avx2(uint64_t q, const uint64_t* lib, int out[4]) {
    const __m256i lookup = _mm256_setr_epi8(
        0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4,
        0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
    const __m256i low_mask = _mm256_set1_epi8(0x0F);
    const __m256i qv = _mm256_set1_epi64x(static_cast<long long>(q));
    const __m256i lv = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(lib));
    const __m256i x = _mm256_xor_si256(qv, lv);
    const __m256i lo = _mm256_and_si256(x, low_mask);
    const __m256i hi = _mm256_and_si256(_mm256_srli_epi16(x, 4), low_mask);
    const __m256i cnt = _mm256_add_epi8(
        _mm256_shuffle_epi8(lookup, lo), _mm256_shuffle_epi8(lookup, hi));
    const __m256i sad = _mm256_sad_epu8(cnt, _mm256_setzero_si256());
    // Four 64-bit lanes, one distance per lane.
    alignas(32) uint64_t lanes[4];
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), sad);
    for (int j = 0; j < 4; ++j) out[j] = static_cast<int>(lanes[j]);
}
#endif

struct EngineScratch {
    std::vector<BestSlot>  slots;    // indexed by manuscript id
    std::vector<uint8_t>   touched;  // manuscript ids present in snapshot
    std::vector<HeapEntry> heap;
};

std::vector<Candidate> engine_single(const Snapshot& snap, uint64_t query_hash,
                                     uint32_t k, EngineScratch& sc,
                                     bool use_avx2) {
    const std::size_t n = snap.size();
    const uint64_t* hashes = snap.hashes();
    const uint32_t* ms = snap.manuscript_ids();
    const uint32_t* vs = snap.version_ids();
    std::size_t i = 0;
#if defined(__x86_64__) || defined(_M_X64)
    if (use_avx2) {
        for (; i + 4 <= n; i += 4) {
            int d[4];
            hamming4_avx2(query_hash, hashes + i, d);  // contiguous SoA load
            for (int j = 0; j < 4; ++j) {
                update_best(sc.slots[ms[i + j]], vs[i + j], d[j]);
            }
        }
    }
#endif
    for (; i < n; ++i) {
        const int d = hamming64_scalar(query_hash, hashes[i]);
        update_best(sc.slots[ms[i]], vs[i], d);
    }

    // Bounded heap of k groups while collecting (no full-group sort).
    sc.heap.clear();
    const HeapWorse worse;
    for (std::size_t m = 0; m < sc.touched.size(); ++m) {
        if (!sc.touched[m]) continue;
        const HeapEntry e{static_cast<uint32_t>(m), sc.slots[m].distance};
        if (sc.heap.size() < k) {
            sc.heap.push_back(e);
            std::push_heap(sc.heap.begin(), sc.heap.end(), worse);
        } else if (group_worse(sc.heap.front(), e)) {
            // The worst kept group is worse than the newcomer: evict it.
            std::pop_heap(sc.heap.begin(), sc.heap.end(), worse);
            sc.heap.back() = e;
            std::push_heap(sc.heap.begin(), sc.heap.end(), worse);
        }
    }
    std::vector<Candidate> out;
    out.reserve(sc.heap.size());
    for (const auto& e : sc.heap) {
        out.push_back(Candidate{e.manuscript_id,
                                sc.slots[e.manuscript_id].version_id,
                                e.distance});
    }
    std::sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) {
        if (a.distance != b.distance) return a.distance < b.distance;
        return a.manuscript_id < b.manuscript_id;
    });
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// Route 1 — literal exhaustive reference
//
// One query at a time: linear scan over every in-library version, an
// unordered_map holding the best version per manuscript, then full group sort.
// Deliberately simple; serves as the correctness oracle.
// ---------------------------------------------------------------------------
std::vector<Candidate> search_ref(const Snapshot& snap, uint64_t query_hash,
                                  uint32_t k, Metrics* metrics) {
    ScratchMeter meter(metrics);
    if (k == 0 || snap.size() == 0) return {};

    std::unordered_map<uint32_t, BestSlot> best;
    best.reserve(snap.size() / 4 + 1);
    meter.note(best.bucket_count() *
               (sizeof(uint32_t) + sizeof(BestSlot) + 16));

    const uint64_t* hashes = snap.hashes();
    const uint32_t* ms = snap.manuscript_ids();
    const uint32_t* vs = snap.version_ids();
    for (std::size_t i = 0, n = snap.size(); i < n; ++i) {
        const int d = hamming64_scalar(query_hash, hashes[i]);
        update_best(best[ms[i]], vs[i], d);
    }
    meter.note(best.bucket_count() *
               (sizeof(uint32_t) + sizeof(BestSlot) + 16));

    std::vector<std::pair<uint32_t, BestSlot>> groups;
    groups.reserve(best.size());
    meter.note(best.bucket_count() *
                   (sizeof(uint32_t) + sizeof(BestSlot) + 16) +
               groups.capacity() *
                   sizeof(std::pair<uint32_t, BestSlot>));
    for (auto& g : best) groups.emplace_back(g.first, g.second);

    return finalize_groups(groups, k);
}

BatchResult search_batch_ref(const Snapshot& snap, const uint64_t* hashes,
                             std::size_t n, uint32_t k) {
    BatchResult res;
    res.per_query.resize(n);
    uint64_t peak = 0;
    for (std::size_t q = 0; q < n; ++q) {
        Metrics m;
        res.per_query[q] = search_ref(snap, hashes[q], k, &m);
        peak = std::max(peak, m.peak_scratch_bytes);
    }
    res.metrics.peak_scratch_bytes = peak;
    return res;
}

// ---------------------------------------------------------------------------
// Route 2 — accelerated engine
//
// Same observable results as the reference route. Differences:
//   * dense manuscript-indexed slot table instead of a hashed map (no rehash,
//     no pointer chasing), reusable across the batch;
//   * bounded k-heap while collecting groups instead of sorting all groups;
//   * AVX2 vpshufb popcount kernel (4 contiguous hashes/pipeline) with scalar
//     POPCNT fallback.
// ---------------------------------------------------------------------------
std::vector<Candidate> search_engine(const Snapshot& snap, uint64_t query_hash,
                                     uint32_t k, Metrics* metrics) {
    ScratchMeter meter(metrics);
    if (k == 0 || snap.size() == 0) return {};

    const uint32_t mx = max_manuscript_id(snap);
    EngineScratch sc;
    sc.slots.assign(static_cast<std::size_t>(mx) + 1, BestSlot{});
    sc.touched.assign(static_cast<std::size_t>(mx) + 1, 0);
    sc.heap.reserve(k);
    const uint32_t* ms = snap.manuscript_ids();
    for (std::size_t i = 0; i < snap.size(); ++i) sc.touched[ms[i]] = 1;
    meter.note(sc.slots.capacity() * sizeof(BestSlot) +
               sc.touched.capacity() * sizeof(uint8_t) +
               sc.heap.capacity() * sizeof(HeapEntry));

    return engine_single(snap, query_hash, k, sc, cpu_has_avx2());
}

BatchResult search_batch_engine(const Snapshot& snap, const uint64_t* hashes,
                                std::size_t n, uint32_t k) {
    return search_batch_engine_forced(snap, hashes, n, k, cpu_has_avx2());
}

BatchResult search_batch_engine_forced(const Snapshot& snap,
                                       const uint64_t* hashes, std::size_t n,
                                       uint32_t k, bool use_avx2) {
    BatchResult res;
    res.per_query.resize(n);
    if (k == 0 || snap.size() == 0 || n == 0) return res;

    ScratchMeter meter(&res.metrics);
    const uint32_t mx = max_manuscript_id(snap);
    EngineScratch sc;
    sc.slots.assign(static_cast<std::size_t>(mx) + 1, BestSlot{});
    sc.touched.assign(static_cast<std::size_t>(mx) + 1, 0);
    sc.heap.reserve(k);
    const uint32_t* ms = snap.manuscript_ids();
    for (std::size_t i = 0; i < snap.size(); ++i) sc.touched[ms[i]] = 1;
    meter.note(sc.slots.capacity() * sizeof(BestSlot) +
               sc.touched.capacity() * sizeof(uint8_t) +
               sc.heap.capacity() * sizeof(HeapEntry));

    for (std::size_t q = 0; q < n; ++q) {
        // Reset touched slots in place; allocations stay reused.
        for (std::size_t m = 0; m < sc.touched.size(); ++m) {
            if (sc.touched[m]) sc.slots[m] = BestSlot{};
        }
        res.per_query[q] = engine_single(snap, hashes[q], k, sc, use_avx2);
    }
    return res;
}

}  // namespace phash
