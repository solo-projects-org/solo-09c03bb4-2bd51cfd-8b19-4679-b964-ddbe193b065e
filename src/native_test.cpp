// SPDX-License-Identifier: MIT
// native_test.cpp — C++ side correctness checks + native benchmark.
//   * exhaustive route vs engine route equality over a synthetic library
//   * delist all-or-nothing and snapshot isolation
//   * timed batch runs for both routes after a warm-up
#include "phash_engine.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>
#include <vector>

using namespace phash;
using Clock = std::chrono::steady_clock;

static int failures = 0;
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            std::printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            ++failures;                                               \
        }                                                             \
    } while (0)

static bool same(const std::vector<Candidate>& a,
                 const std::vector<Candidate>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].manuscript_id != b[i].manuscript_id ||
            a[i].version_id != b[i].version_id ||
            a[i].distance != b[i].distance)
            return false;
    }
    return true;
}

int main(int argc, char** argv) {
    const std::size_t n_versions = argc > 1 ? std::atoll(argv[1]) : 200000;
    const std::size_t n_queries  = argc > 2 ? std::atoll(argv[2]) : 32;
    const uint32_t k             = argc > 3 ? static_cast<uint32_t>(std::atoi(argv[3])) : 5;

    std::printf("CPU: popcnt=%d avx2=%d\n", cpu_has_popcnt(), cpu_has_avx2());

    // --- Build a deterministic synthetic library -------------------------
    std::mt19937_64 rng(0x5EED1234ABCDULL);
    std::vector<Version> lib;
    lib.reserve(n_versions);
    const uint32_t n_manuscripts = 40000;
    const uint32_t per = 5;
    for (uint32_t m = 1; m <= n_manuscripts; ++m) {
        uint64_t base = rng();
        for (uint32_t v = 1; v <= per; ++v) {
            // Crop variants: perturb a few low bits of the manuscript base.
            uint64_t h = base ^ (static_cast<uint64_t>(rng() & 0x3F)
                                 << ((v - 1) * 7 % 57));
            lib.push_back(Version{h, m, v});
        }
    }
    if (lib.size() > n_versions) lib.resize(n_versions);
    Snapshot snap = build_snapshot(std::move(lib));
    std::printf("library: %zu versions, %u manuscripts\n", snap.size(),
                n_manuscripts);

    std::vector<uint64_t> queries(n_queries);
    for (std::size_t i = 0; i < n_queries; ++i) queries[i] = rng();

    // --- Route equality ---------------------------------------------------
    for (std::size_t q = 0; q < n_queries; ++q) {
        auto a = search_ref(snap, queries[q], k);
        auto b = search_engine(snap, queries[q], k);
        CHECK(same(a, b), "ref == engine on initial snapshot");
        if (a.size() < k) CHECK(false, "expected full k rows");
        // Tie/ordering checks.
        for (std::size_t i = 1; i < a.size(); ++i) {
            CHECK(a[i - 1].distance < a[i].distance ||
                      (a[i - 1].distance == a[i].distance &&
                       a[i - 1].manuscript_id < a[i].manuscript_id),
                  "group ordering (distance, manuscript)");
        }
    }

    // --- Scalar POPCNT fallback path (bypass CPUID dispatch) -------------
    {
        auto avx = search_batch_engine(snap, queries.data(), n_queries, k);
        auto scalar = search_batch_engine_forced(snap, queries.data(),
                                                 n_queries, k, false);
        bool eq = avx.per_query.size() == scalar.per_query.size();
        for (std::size_t q = 0; eq && q < n_queries; ++q)
            eq = same(avx.per_query[q], scalar.per_query[q]);
        CHECK(eq, "scalar POPCNT fallback matches the AVX2 kernel");
        if (eq) std::printf("scalar fallback path executed and verified\n");
    }
    {
        auto refb = search_batch_ref(snap, queries.data(), n_queries, k);
        auto scalar = search_batch_engine_forced(snap, queries.data(),
                                                 n_queries, k, false);
        bool eq = true;
        for (std::size_t q = 0; q < n_queries; ++q)
            eq = eq && same(refb.per_query[q], scalar.per_query[q]);
        CHECK(eq, "scalar fallback matches exhaustive reference");
    }

    // --- Deterministic tiny case with hand-checked expectations ----------
    {
        std::vector<Version> tiny = {
            {0x0000000000000000ULL, 1, 1},
            {0x0000000000000003ULL, 1, 2},  // dist 2; v1 closer (dist 0)
            {0x8000000000000000ULL, 2, 1},  // dist 1
            {0x0000000000000003ULL, 2, 2},  // dist 2
            {0x8000000000000000ULL, 3, 7},  // dist 1, tie with manuscript 2
        };
        Snapshot ts = build_snapshot(std::move(tiny));
        auto r = search_engine(ts, 0ULL, 3);
        CHECK(r.size() == 3, "tiny: 3 manuscript groups");
        CHECK(r[0].manuscript_id == 1 && r[0].version_id == 1 &&
                  r[0].distance == 0,
              "tiny: m1 best version is v1 dist 0");
        CHECK(r[1].manuscript_id == 2 && r[1].version_id == 1 &&
                  r[1].distance == 1,
              "tiny: distance tie broken by manuscript id (m2 before m3)");
        CHECK(r[2].manuscript_id == 3 && r[2].version_id == 7 &&
                  r[2].distance == 1,
              "tiny: m3 follows m2 at same distance");
    }

    // --- Delist all-or-nothing -------------------------------------------
    {
        std::vector<std::pair<uint32_t, uint32_t>> bad = {
            {1, 1}, {999999, 1}};
        Snapshot tmp;
        CHECK(!delist(snap, bad, tmp), "unknown version rejects whole batch");
        CHECK(tmp.size() == 0, "rejected delist leaves no new snapshot");

        // Keep a copy of the shared snapshot handle (RCU pin emulation).
        Snapshot before = snap;

        std::vector<std::pair<uint32_t, uint32_t>> good;
        for (uint32_t v = 1; v <= per; ++v) good.emplace_back(1u, v);
        Snapshot after;
        CHECK(delist(snap, good, after), "valid delist succeeds");
        CHECK(after.size() == snap.size() - per, "delist removes exactly 5");
        CHECK(!after.contains(1, 1), "delisted version gone");
        CHECK(after.contains(2, 1), "other versions remain");

        // Old snapshot still answers with pre-delist content: the pinned
        // copy must still CONTAIN the delisted versions, and a search using
        // manuscript 1's own hash must return it (it is distance 0 there).
        CHECK(before.contains(1, 1), "pinned snapshot keeps delisted version");
        {
            const uint64_t m1_hash = before.hashes()[0];  // sorted: m1 first
            auto old_hit = search_ref(before, m1_hash, k);
            bool saw_m1 = false;
            for (auto& c : old_hit) saw_m1 |= c.manuscript_id == 1;
            CHECK(saw_m1, "pinned snapshot still returns manuscript 1");
            auto new_hit = search_engine(after, m1_hash, k);
            for (auto& c : new_hit)
                CHECK(c.manuscript_id != 1,
                      "new snapshot excludes delisted m1");
        }

        // Routes agree after delist as well.
        for (std::size_t q = 0; q < n_queries; ++q) {
            CHECK(same(search_ref(after, queries[q], k),
                       search_engine(after, queries[q], k)),
                  "ref == engine after delist");
        }
        snap = std::move(after);
    }

    // --- Timed batch runs (warm-up first) --------------------------------
    auto bench = [&](int route) {
        for (int w = 0; w < 2; ++w) {
            if (route == 0) search_batch_ref(snap, queries.data(), n_queries, k);
            else search_batch_engine(snap, queries.data(), n_queries, k);
        }
        const int repeats = 20;
        auto t0 = Clock::now();
        BatchResult res;
        for (int r = 0; r < repeats; ++r) {
            res = route == 0
                ? search_batch_ref(snap, queries.data(), n_queries, k)
                : search_batch_engine(snap, queries.data(), n_queries, k);
        }
        auto t1 = Clock::now();
        double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
        double per_batch_ms = us / repeats / 1000.0;
        std::printf("route %s: %.3f ms/batch (%zu queries, k=%u), "
                    "peak scratch %.1f KiB\n",
                    route == 0 ? "ref     " : "engine  ", per_batch_ms,
                    n_queries, k, res.metrics.peak_scratch_bytes / 1024.0);
        return res;
    };
    auto rr = bench(0);
    auto er = bench(1);
    for (std::size_t q = 0; q < n_queries; ++q)
        CHECK(same(rr.per_query[q], er.per_query[q]),
              "batched ref == engine results");

    // --- Timed delist -----------------------------------------------------
    {
        std::vector<std::pair<uint32_t, uint32_t>> batch;
        for (uint32_t m = 2; m <= 401; ++m) batch.emplace_back(m, 1u);  // 400
        Snapshot next;
        auto t0 = Clock::now();
        bool ok = delist(snap, batch, next);
        auto t1 = Clock::now();
        CHECK(ok, "benchmark delist succeeds");
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        std::printf("delist: %zu versions in %.3f ms (snapshot %zu -> %zu)\n",
                    batch.size(), ms, snap.size(), next.size());
    }

    if (failures == 0) std::printf("ALL NATIVE CHECKS PASSED\n");
    else std::printf("%d NATIVE CHECK(S) FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
