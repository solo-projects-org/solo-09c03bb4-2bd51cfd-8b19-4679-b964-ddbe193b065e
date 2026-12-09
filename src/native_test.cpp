// SPDX-License-Identifier: MIT
// native_test.cpp — C++ side correctness checks + native benchmark.
//   * exhaustive route vs engine route equality over a synthetic library
//   * delist all-or-nothing and snapshot isolation
//   * timed batch runs for both routes after a warm-up
#include "phash_engine.h"
#include "phash_inventory.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <utility>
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

// ---------------------------------------------------------------------------
// Inventory correctness: independent brute-force oracle over a small library.
// Builds the manuscript graph (closest-pair edge weights), connected
// components and a deterministic Kruskal MST, then compares field by field.
// ---------------------------------------------------------------------------
static int hamming(uint64_t a, uint64_t b) {
    return __builtin_popcountll(a ^ b);
}

struct OracleEdge {
    int distance;
    uint32_t va, vb;
};

static bool inventory_oracle_check(const std::vector<Version>& lib,
                                   int max_distance) {
    Snapshot snap = build_snapshot(std::vector<Version>(lib));
    InventoryResult got = inventory(snap, max_distance);

    std::map<uint32_t, std::vector<std::pair<uint32_t, uint64_t>>> per;
    for (const auto& v : lib)
        per[v.manuscript_id].push_back({v.version_id, v.hash});
    std::vector<uint32_t> mids;
    for (auto& kv : per) mids.push_back(kv.first);

    // Brute-force closest-pair edge between every manuscript pair.
    std::map<std::pair<uint32_t, uint32_t>, OracleEdge> edges;
    std::map<uint32_t, std::set<uint32_t>> adj;
    for (std::size_t i = 0; i < mids.size(); ++i) {
        for (std::size_t j = i + 1; j < mids.size(); ++j) {
            const uint32_t a = mids[i], b = mids[j];
            bool any = false;
            int best_d = 99;
            uint32_t best_va = 0, best_vb = 0;
            for (auto& va : per[a])
                for (auto& vb : per[b]) {
                    int d = hamming(va.second, vb.second);
                    if (d <= max_distance &&
                        (!any || d < best_d ||
                         (d == best_d &&
                          (va.first < best_va ||
                           (va.first == best_va && vb.first < best_vb))))) {
                        any = true;
                        best_d = d;
                        best_va = va.first;
                        best_vb = vb.first;
                    }
                }
            if (any) {
                edges[{a, b}] = OracleEdge{best_d, best_va, best_vb};
                adj[a].insert(b);
                adj[b].insert(a);
            }
        }
    }

    // Connected components with >= 2 members.
    std::set<uint32_t> seen;
    std::vector<std::vector<uint32_t>> exp_groups;
    for (uint32_t m : mids) {
        if (seen.count(m)) continue;
        std::vector<uint32_t> comp;
        std::vector<uint32_t> stack{m};
        while (!stack.empty()) {
            uint32_t x = stack.back();
            stack.pop_back();
            if (seen.count(x)) continue;
            seen.insert(x);
            comp.push_back(x);
            for (uint32_t y : adj[x])
                if (!seen.count(y)) stack.push_back(y);
        }
        std::sort(comp.begin(), comp.end());
        if (comp.size() >= 2) exp_groups.push_back(comp);
    }
    std::sort(exp_groups.begin(), exp_groups.end(),
              [](const auto& a, const auto& b) { return a.front() < b.front(); });

    bool ok = got.groups.size() == exp_groups.size();
    CHECK(ok, "inventory: group count matches oracle");
    CHECK(got.node_count == mids.size(), "inventory: node count");
    CHECK(got.edge_count == edges.size(), "inventory: edge count");
    if (!ok) return false;

    for (std::size_t gi = 0; gi < exp_groups.size(); ++gi) {
        const auto& exp = exp_groups[gi];
        const auto& g = got.groups[gi];
        CHECK(g.manuscripts == exp, "inventory: group members");
        CHECK(g.tree.size() + 1 == exp.size(),
              "inventory: MST has members-1 edges");

        // Deterministic Kruskal over the brute-force edges of this component.
        std::set<uint32_t> cs(exp.begin(), exp.end());
        struct Row { int d; uint32_t a, b, va, vb; };
        std::vector<Row> ce;
        for (auto& kv : edges)
            if (cs.count(kv.first.first) && cs.count(kv.first.second))
                ce.push_back({kv.second.distance, kv.first.first,
                              kv.first.second, kv.second.va, kv.second.vb});
        std::sort(ce.begin(), ce.end(), [](const Row& x, const Row& y) {
            if (x.d != y.d) return x.d < y.d;
            if (x.a != y.a) return x.a < y.a;
            return x.b < y.b;
        });
        std::map<uint32_t, uint32_t> parent;
        for (uint32_t m : exp) parent[m] = m;
        auto find = [&](uint32_t x) {
            while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
            return x;
        };
        std::vector<Row> exp_tree;
        for (auto& r : ce)
            if (find(r.a) != find(r.b)) {
                parent[find(r.a)] = find(r.b);
                exp_tree.push_back(r);
            }
        CHECK(g.tree.size() == exp_tree.size(), "inventory: tree length");
        for (std::size_t t = 0; t < exp_tree.size(); ++t) {
            const auto& e = g.tree[t];
            const auto& x = exp_tree[t];
            CHECK(e.distance == x.d && e.manuscript_a == x.a &&
                      e.manuscript_b == x.b && e.version_a == x.va &&
                      e.version_b == x.vb,
                  "inventory: MST edge + closest version pair");
        }
    }
    return true;
}

static void run_inventory_tests() {
    std::printf("[inventory] hand-built topology\n");
    {
        // Two clusters plus an isolated manuscript; ties and chains included.
        std::vector<Version> lib = {
            {0x0000000000000000ULL, 1, 1},
            {0x0000000000000001ULL, 1, 2},
            {0x0000000000000003ULL, 2, 1},  // d1 from m1v2, d2 from m1v1
            {0x8000000000000000ULL, 3, 1},  // d1 from m1v1
            {0xFFFFFFFF00000000ULL, 4, 1},  // isolated
            {0x0000000000000F00ULL, 5, 1},
            {0x0000000000000F01ULL, 6, 1},  // d1 from m5
        };
        for (int t = 0; t <= 2; ++t)
            inventory_oracle_check(lib, t);
    }
    std::printf("[inventory] randomized libraries vs brute-force oracle\n");
    std::mt19937_64 rng(0x1234ABCD5678ULL);
    for (int trial = 0; trial < 40; ++trial) {
        std::vector<Version> lib;
        const uint32_t nms = 1 + rng() % 16;
        std::set<uint32_t> used;
        uint32_t next_m = 1;
        for (uint32_t k = 0; k < nms; ++k) {
            uint32_t m = next_m + static_cast<uint32_t>(rng() % 3);
            while (used.count(m)) ++m;
            used.insert(m);
            next_m = m + 1;
            const uint64_t base = rng();
            const uint32_t nver = 1 + rng() % 3;
            for (uint32_t v = 1; v <= nver; ++v) {
                uint64_t h = (rng() % 4 == 0u) ? rng() : base;
                int flips = rng() % 4;
                for (int f = 0; f < flips; ++f)
                    h ^= 1ULL << (rng() % 64);
                lib.push_back({h, m, v});
            }
        }
        for (int t = 0; t <= 2; ++t)
            inventory_oracle_check(lib, t);
    }
    std::printf("[inventory] invalid threshold rejected\n");
    {
        std::vector<Version> lib{{0x1ULL, 1, 1}, {0x2ULL, 2, 1}};
        Snapshot snap = build_snapshot(std::move(lib));
        bool threw = false;
        try { (void)inventory(snap, 3); }
        catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw, "inventory: max_distance=3 throws");
        threw = false;
        try { (void)inventory(snap, -1); }
        catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw, "inventory: max_distance=-1 throws");
    }
    std::printf("[inventory] empty snapshot returns no groups\n");
    {
        Snapshot empty = build_snapshot({});
        InventoryResult r = inventory(empty, 2);
        CHECK(r.groups.empty() && r.node_count == 0 && r.edge_count == 0,
              "inventory: empty snapshot");
    }
}

int main(int argc, char** argv) {
    const std::size_t n_versions = argc > 1 ? std::atoll(argv[1]) : 200000;
    const std::size_t n_queries  = argc > 2 ? std::atoll(argv[2]) : 32;
    const uint32_t k             = argc > 3 ? static_cast<uint32_t>(std::atoi(argv[3])) : 5;

    std::printf("CPU: popcnt=%d avx2=%d\n", cpu_has_popcnt(), cpu_has_avx2());

    // --- Inventory grouping + MST against a brute-force oracle ------------
    run_inventory_tests();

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
