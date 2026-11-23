#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/title_index.hpp"
#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

struct BenchOptions {
    std::filesystem::path data_dir = "data/processed";
    std::uint32_t seed = 42u;
    bool strict = false;
    bool show_help = false;
};

struct LatencyStats {
    double mean_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double max_ms = 0.0;
};

[[nodiscard]] std::uint64_t splitMix64(std::uint64_t& state) noexcept {
    state += 0x9e3779b97f4a7c15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30u)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27u)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31u);
}

[[nodiscard]] std::expected<std::uint32_t, std::string> parseUnsigned32(
    std::string_view flag, std::string_view raw) {
    if (raw.empty()) {
        return std::unexpected(std::format("Empty value for {}", flag));
    }
    std::uint32_t val = 0u;
    const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), val);
    if (ec != std::errc{} || ptr != raw.data() + raw.size()) {
        return std::unexpected(std::format("Invalid integer '{}' for {}", raw, flag));
    }
    return val;
}

void printUsage(std::string_view argv0) {
    std::cout
        << "Usage: " << argv0 << " [options]\n"
        << "Options:\n"
        << "  --data-dir <dir>   Processed dataset directory (default: data/processed)\n"
        << "  --seed <S>         Deterministic RNG seed (default: 42)\n"
        << "  --strict           Exit non-zero if any spec.md Section 6 budget misses\n"
        << "  --help, -h         Show this help message\n";
}

[[nodiscard]] std::expected<BenchOptions, std::string> parseCli(int argc, char* argv[]) {
    BenchOptions opts;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        auto requireNext = [&](std::string_view flag) -> std::expected<std::string_view, std::string> {
            if (i + 1 >= argc) {
                return std::unexpected(std::format("Missing value after {}", flag));
            }
            return std::string_view(argv[++i]);
        };

        if (arg == "--help" || arg == "-h") {
            opts.show_help = true;
            return opts;
        }
        if (arg == "--data-dir") {
            auto val = requireNext(arg);
            if (!val) {
                return std::unexpected(std::move(val.error()));
            }
            opts.data_dir = std::filesystem::path(*val);
            continue;
        }
        if (arg == "--seed") {
            auto val = requireNext(arg);
            if (!val) {
                return std::unexpected(std::move(val.error()));
            }
            auto parsed = parseUnsigned32(arg, *val);
            if (!parsed) {
                return std::unexpected(std::move(parsed.error()));
            }
            opts.seed = *parsed;
            continue;
        }
        if (arg == "--strict") {
            opts.strict = true;
            continue;
        }
        return std::unexpected(std::format("Unknown option: {}", arg));
    }
    return opts;
}

[[nodiscard]] double toMs(
    std::chrono::steady_clock::time_point start,
    std::chrono::steady_clock::time_point end) noexcept {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

[[nodiscard]] LatencyStats summarizeLatencies(std::vector<double> samples) {
    LatencyStats out{};
    if (samples.empty()) {
        return out;
    }
    std::ranges::sort(samples);
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    out.mean_ms = sum / static_cast<double>(samples.size());
    const auto percentile = [&samples](double q) noexcept -> double {
        const double pos = q * static_cast<double>(samples.size() - 1u);
        const auto lo = static_cast<std::size_t>(pos);
        const auto hi = std::min(samples.size() - 1u, lo + 1u);
        const double frac = pos - static_cast<double>(lo);
        return samples[lo] + (samples[hi] - samples[lo]) * frac;
    };
    out.p50_ms = percentile(0.50);
    out.p95_ms = percentile(0.95);
    out.max_ms = samples.back();
    return out;
}

[[nodiscard]] std::uint64_t safeFileSize(const std::filesystem::path& p) noexcept {
    std::error_code ec;
    const std::uintmax_t sz = std::filesystem::file_size(p, ec);
    if (ec || sz == static_cast<std::uintmax_t>(-1)) {
        return 0u;
    }
    return static_cast<std::uint64_t>(sz);
}

[[nodiscard]] double toMiB(std::uint64_t bytes) noexcept {
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

[[nodiscard]] std::vector<std::string> extractAlphaTokens(std::string_view title) {
    std::vector<std::string> tokens;
    std::string cur;
    for (const char ch : title) {
        const bool is_alpha =
            (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
        if (is_alpha) {
            cur.push_back(ch);
        } else if (!cur.empty()) {
            if (cur.size() >= 4u) {
                tokens.push_back(std::move(cur));
            }
            cur.clear();
        }
    }
    if (cur.size() >= 4u) {
        tokens.push_back(std::move(cur));
    }
    return tokens;
}

[[nodiscard]] std::string mutateOneTypoChar(std::string key) {
    if (key.empty()) {
        return key;
    }
    std::size_t target = key.size() / 2u;
    if (key[target] == ' ' && target + 1u < key.size()) {
        ++target;
    }
    const char orig = key[target];
    if (orig >= 'a' && orig < 'z') {
        key[target] = static_cast<char>(orig + 1);
    } else if (orig == 'z') {
        key[target] = 'a';
    } else {
        key[target] = 'x';
    }
    return key;
}

}  // namespace

int main(int argc, char* argv[]) {
    const auto opts_res = parseCli(argc, argv);
    if (!opts_res) {
        std::cerr << "Error: " << opts_res.error() << '\n';
        printUsage(argc > 0 ? argv[0] : "wiki_bench");
        return 1;
    }
    const BenchOptions& opts = *opts_res;
    if (opts.show_help) {
        printUsage(argc > 0 ? argv[0] : "wiki_bench");
        return 0;
    }

    const std::filesystem::path graph_path = opts.data_dir / "graph.bin";
    const std::filesystem::path layout_path = opts.data_dir / "layout.bin";
    const std::filesystem::path db_path = opts.data_dir / "articles.db";

    // -------------------------------------------------------------------------
    // 1. Cold Startup Load & Index Initialization (Budget: < 1000 ms)
    // -------------------------------------------------------------------------
    wiki::storage::MappedGraphStore store;
    const auto t_store_0 = std::chrono::steady_clock::now();
    if (auto res = store.load(opts.data_dir); !res) {
        std::cerr << "Failed to load MappedGraphStore from '" << opts.data_dir.string()
                  << "': " << res.error() << '\n';
        return 1;
    }
    const auto t_store_1 = std::chrono::steady_clock::now();
    const double load_store_ms = toMs(t_store_0, t_store_1);

    wiki::storage::ArticleDatabase db;
    const auto t_db_0 = std::chrono::steady_clock::now();
    if (auto res = db.openReadOnly(db_path); !res) {
        std::cerr << "Failed to open articles.db at '" << db_path.string()
                  << "': " << res.error() << '\n';
        return 1;
    }
    const auto t_db_1 = std::chrono::steady_clock::now();
    const double open_db_ms = toMs(t_db_0, t_db_1);

    const wiki::core::CsrGraph& graph = store.graph();
    const auto t_rank_0 = std::chrono::steady_clock::now();
    const wiki::core::DefaultSearchRanker ranker(graph);
    const auto t_rank_1 = std::chrono::steady_clock::now();
    const double init_ranker_ms = toMs(t_rank_0, t_rank_1);

    const double total_startup_ms = load_store_ms + open_db_ms + init_ranker_ms;

    // -------------------------------------------------------------------------
    // 2. Mapped & Hot Graph Memory Footprint (Budget: < 300 MB)
    // -------------------------------------------------------------------------
    const std::uint64_t graph_bytes = safeFileSize(graph_path);
    const std::uint64_t layout_bytes = safeFileSize(layout_path);
    const std::uint64_t db_bytes = safeFileSize(db_path);

    const bool leftover_wal =
        std::filesystem::exists(std::filesystem::path(db_path).concat("-wal"));
    const bool leftover_shm =
        std::filesystem::exists(std::filesystem::path(db_path).concat("-shm"));

    const std::uint32_t node_count = graph.nodeCount();
    const std::uint32_t edge_count = graph.edgeCount();

    const std::uint64_t ranker_bytes = ranker.memoryUsageBytes();
    const std::uint64_t hot_ram_bytes = graph_bytes + layout_bytes + ranker_bytes;

    // -------------------------------------------------------------------------
    // Partition node pools deterministically for traversal / search queries
    // -------------------------------------------------------------------------
    std::vector<wiki::core::DocId> normal_lcc_nodes;
    std::vector<wiki::core::DocId> orphan_or_deadend_nodes;
    std::vector<wiki::core::DocId> readable_titles;
    normal_lcc_nodes.reserve(node_count);
    readable_titles.reserve(node_count);

    for (wiki::core::DocId id = 0u; id < node_count; ++id) {
        const auto& meta = graph.meta(id);
        const auto scls = meta.structuralClassEnum();
        if (scls == wiki::core::StructuralClass::Normal &&
            meta.isInLargestComponent() &&
            meta.in_degree > 0u &&
            meta.out_degree > 0u) {
            normal_lcc_nodes.push_back(id);
        } else if (scls == wiki::core::StructuralClass::Orphan ||
                   scls == wiki::core::StructuralClass::DeadEnd ||
                   scls == wiki::core::StructuralClass::DeadEndOrphan) {
            orphan_or_deadend_nodes.push_back(id);
        }
        if (graph.title(id).size() >= 4u) {
            readable_titles.push_back(id);
        }
    }

    std::uint64_t rng = static_cast<std::uint64_t>(opts.seed) ^ 0x517cc1b727220a95ULL;
    auto pickFrom = [&rng](const std::vector<wiki::core::DocId>& pool) noexcept -> wiki::core::DocId {
        if (pool.empty()) {
            return wiki::core::kInvalidDocId;
        }
        return pool[static_cast<std::size_t>(splitMix64(rng) % pool.size())];
    };

    // -------------------------------------------------------------------------
    // 3. Autocomplete Keystroke Latency (Budget: < 2 ms)
    // -------------------------------------------------------------------------
    struct SearchQueryCase {
        std::string query;
        std::size_t group = 0u;  // 0=prefix3, 1=prefix6, 2=exact, 3=typo
    };
    std::vector<SearchQueryCase> autocomplete_queries;
    autocomplete_queries.reserve(200u);
    if (!readable_titles.empty()) {
        for (std::size_t q = 0u; q < 50u; ++q) {
            const auto id = pickFrom(readable_titles);
            std::string key = wiki::core::normalizeSearchKey(graph.title(id));
            if (key.size() > 3u) {
                key.resize(3u);
            }
            if (!key.empty()) {
                autocomplete_queries.push_back(SearchQueryCase{std::move(key), 0u});
            }
        }
        for (std::size_t q = 0u; q < 50u; ++q) {
            const auto id = pickFrom(readable_titles);
            std::string key = wiki::core::normalizeSearchKey(graph.title(id));
            if (key.size() > 6u) {
                key.resize(6u);
            }
            if (!key.empty()) {
                autocomplete_queries.push_back(SearchQueryCase{std::move(key), 1u});
            }
        }
        for (std::size_t q = 0u; q < 50u; ++q) {
            const auto id = pickFrom(readable_titles);
            std::string key = wiki::core::normalizeSearchKey(graph.title(id));
            if (!key.empty()) {
                autocomplete_queries.push_back(SearchQueryCase{std::move(key), 2u});
            }
        }
        for (std::size_t q = 0u; q < 50u; ++q) {
            const auto id = pickFrom(readable_titles);
            std::string key = wiki::core::normalizeSearchKey(graph.title(id));
            if (!key.empty()) {
                autocomplete_queries.push_back(
                    SearchQueryCase{mutateOneTypoChar(std::move(key)), 3u});
            }
        }
    }

    // Warm up allocator / cache across 5 queries.
    volatile std::size_t sink = 0u;
    for (std::size_t w = 0u; w < std::min<std::size_t>(5u, autocomplete_queries.size()); ++w) {
        sink = sink + ranker.search(autocomplete_queries[w].query, 20u).size();
    }

    std::vector<double> search_ms;
    std::array<std::vector<double>, 4> search_group_ms;
    search_ms.reserve(autocomplete_queries.size());
    for (const SearchQueryCase& item : autocomplete_queries) {
        const auto t0 = std::chrono::steady_clock::now();
        const auto hits = ranker.search(item.query, 20u);
        const auto t1 = std::chrono::steady_clock::now();
        const double dt = toMs(t0, t1);
        sink = sink + hits.size();
        search_ms.push_back(dt);
        search_group_ms[item.group].push_back(dt);
    }
    const LatencyStats search_stats = summarizeLatencies(std::move(search_ms));
    const LatencyStats prefix3_stats = summarizeLatencies(std::move(search_group_ms[0]));
    const LatencyStats prefix6_stats = summarizeLatencies(std::move(search_group_ms[1]));
    const LatencyStats exact_stats = summarizeLatencies(std::move(search_group_ms[2]));
    const LatencyStats typo_stats = summarizeLatencies(std::move(search_group_ms[3]));

    // -------------------------------------------------------------------------
    // 4. Bidirectional Shortest Path Latency (Budget: < 5 ms)
    // -------------------------------------------------------------------------
    std::vector<double> bfs_all_ms;
    std::vector<double> bfs_lcc_ms;
    bfs_all_ms.reserve(120u);
    bfs_lcc_ms.reserve(100u);
    std::size_t bfs_found_count = 0u;
    std::uint64_t bfs_hop_sum = 0u;

    const wiki::core::PathFilter default_filter{};
    if (normal_lcc_nodes.size() >= 2u) {
        for (std::size_t i = 0u; i < 100u; ++i) {
            const auto u = pickFrom(normal_lcc_nodes);
            auto v = pickFrom(normal_lcc_nodes);
            if (u == v) {
                v = normal_lcc_nodes[(static_cast<std::size_t>(i) + 1u) % normal_lcc_nodes.size()];
            }
            const auto t0 = std::chrono::steady_clock::now();
            const auto res = wiki::core::findShortestPath(graph, u, v, default_filter);
            const auto t1 = std::chrono::steady_clock::now();
            const double dt = toMs(t0, t1);
            bfs_all_ms.push_back(dt);
            bfs_lcc_ms.push_back(dt);
            if (res.found) {
                ++bfs_found_count;
                bfs_hop_sum += res.distance;
            }
            sink = sink + res.path.size();
        }
    }
    if (!normal_lcc_nodes.empty() && !orphan_or_deadend_nodes.empty()) {
        for (std::size_t i = 0u; i < 20u; ++i) {
            const auto u = pickFrom(normal_lcc_nodes);
            const auto v = pickFrom(orphan_or_deadend_nodes);
            const auto t0 = std::chrono::steady_clock::now();
            const auto res = wiki::core::findShortestPath(graph, u, v, default_filter);
            const auto t1 = std::chrono::steady_clock::now();
            bfs_all_ms.push_back(toMs(t0, t1));
            if (res.found) {
                ++bfs_found_count;
                bfs_hop_sum += res.distance;
            }
            sink = sink + res.path.size();
        }
    }
    const std::size_t bfs_trial_count = bfs_all_ms.size();
    const std::size_t bfs_lcc_trial_count = bfs_lcc_ms.size();
    const LatencyStats bfs_stats = summarizeLatencies(std::move(bfs_all_ms));
    const LatencyStats bfs_lcc_stats = summarizeLatencies(std::move(bfs_lcc_ms));

    // -------------------------------------------------------------------------
    // 5. 1-10 Hop Separation Wavefront Latency (Budget: < 25 ms)
    // -------------------------------------------------------------------------
    std::vector<wiki::core::DocId> hub_sorted = normal_lcc_nodes;
    const std::size_t top_hubs = std::min<std::size_t>(5u, hub_sorted.size());
    if (top_hubs > 0u) {
        std::ranges::partial_sort(
            hub_sorted.begin(),
            hub_sorted.begin() + static_cast<std::ptrdiff_t>(top_hubs),
            hub_sorted.end(),
            [&graph](wiki::core::DocId a, wiki::core::DocId b) noexcept {
                return graph.meta(a).in_degree > graph.meta(b).in_degree;
            });
    }

    std::vector<wiki::core::DocId> wave_seeds;
    wave_seeds.reserve(20u);
    for (std::size_t i = 0u; i < top_hubs; ++i) {
        wave_seeds.push_back(hub_sorted[i]);
    }
    while (wave_seeds.size() < 20u && !normal_lcc_nodes.empty()) {
        wave_seeds.push_back(pickFrom(normal_lcc_nodes));
    }

    std::vector<double> wave_ms;
    wave_ms.reserve(wave_seeds.size());
    std::uint64_t wave_reachable_sum = 0u;
    std::uint64_t wave_reachable_max = 0u;
    for (const auto seed_id : wave_seeds) {
        const auto t0 = std::chrono::steady_clock::now();
        const auto wave = wiki::core::computeHopWavefront(graph, seed_id, 200u);
        const auto t1 = std::chrono::steady_clock::now();
        wave_ms.push_back(toMs(t0, t1));

        std::uint64_t reachable = 0u;
        for (const auto& lvl : wave.levels) {
            reachable += lvl.total_count;
        }
        wave_reachable_sum += reachable;
        wave_reachable_max = std::max(wave_reachable_max, reachable);
        sink = sink + wave.levels[0].top_ranked.size();
    }
    const LatencyStats wave_stats = summarizeLatencies(std::move(wave_ms));

    // -------------------------------------------------------------------------
    // 6. SQLite On-Demand Article Fetch & FTS5 Body Search
    // -------------------------------------------------------------------------
    std::vector<double> fetch_ms;
    std::uint64_t fetched_html_bytes = 0u;
    std::size_t fetch_ok = 0u;
    const std::size_t fetch_trials = (node_count > 0u) ? 50u : 0u;
    fetch_ms.reserve(fetch_trials);
    for (std::size_t i = 0u; i < fetch_trials; ++i) {
        const auto id = static_cast<wiki::core::DocId>(splitMix64(rng) % node_count);
        const auto t0 = std::chrono::steady_clock::now();
        const auto rec = db.fetchArticle(id);
        const auto t1 = std::chrono::steady_clock::now();
        fetch_ms.push_back(toMs(t0, t1));
        if (rec) {
            ++fetch_ok;
            fetched_html_bytes += rec->html_body.size();
            sink = sink + rec->title.size();
        }
    }
    const LatencyStats fetch_stats = summarizeLatencies(std::move(fetch_ms));

    std::vector<std::string> fts_terms;
    fts_terms.reserve(20u);
    for (std::size_t attempt = 0u; attempt < 200u && fts_terms.size() < 20u; ++attempt) {
        const auto id = pickFrom(readable_titles);
        if (id == wiki::core::kInvalidDocId) {
            break;
        }
        auto toks = extractAlphaTokens(graph.title(id));
        if (!toks.empty()) {
            fts_terms.push_back(std::move(toks.front()));
        }
    }

    std::vector<double> fts_ms;
    fts_ms.reserve(fts_terms.size());
    std::size_t fts_total_hits = 0u;
    for (const std::string& term : fts_terms) {
        const auto t0 = std::chrono::steady_clock::now();
        const auto hits = db.searchFullText(term, 20u);
        const auto t1 = std::chrono::steady_clock::now();
        fts_ms.push_back(toMs(t0, t1));
        if (hits) {
            fts_total_hits += hits->size();
            sink = sink + hits->size();
        }
    }
    const LatencyStats fts_stats = summarizeLatencies(std::move(fts_ms));

    // -------------------------------------------------------------------------
    // Print Report & Section 6 Budget Checks
    // -------------------------------------------------------------------------
    const double hot_ram_mib = toMiB(hot_ram_bytes);
    const bool pass_startup = total_startup_ms < 1000.0;
    const bool pass_ram = hot_ram_mib < 300.0;
    const bool pass_autocomplete = !autocomplete_queries.empty() && search_stats.p95_ms < 2.0;
    const bool pass_bfs = (bfs_stats.p95_ms < 5.0) && (normal_lcc_nodes.size() >= 2u);
    const bool pass_wavefront = !wave_seeds.empty() && wave_stats.p95_ms < 25.0;
    const bool all_pass =
        pass_startup && pass_ram && pass_autocomplete && pass_bfs && pass_wavefront;

    std::cout << std::fixed << std::setprecision(3)
              << "\n=== SimpleWiki Performance Benchmark (spec.md Section 6) ===\n"
              << "Dataset Dir      : " << opts.data_dir.string() << '\n'
              << "Nodes / Edges    : " << node_count << " / " << edge_count << '\n'
              << "SQLite Sidecars  : -wal=" << (leftover_wal ? "PRESENT" : "absent")
              << " | -shm=" << (leftover_shm ? "PRESENT" : "absent") << '\n'
              << "Checksum Sink    : " << sink << "\n\n"
              << "[1] Cold Startup & Index Init:\n"
              << "    MappedGraphStore::load : " << load_store_ms << " ms\n"
              << "    ArticleDatabase::open  : " << open_db_ms << " ms\n"
              << "    DefaultSearchRanker    : " << init_ranker_ms << " ms\n"
              << "    Total Cold Startup     : " << total_startup_ms << " ms\n\n"
              << "[2] Storage & Hot Graph RAM Footprint:\n"
              << "    graph.bin (mapped)     : " << toMiB(graph_bytes) << " MiB\n"
              << "    layout.bin (mapped)    : " << toMiB(layout_bytes) << " MiB\n"
              << "    SearchRanker (exact)   : " << toMiB(ranker_bytes) << " MiB\n"
              << "    Total Hot Graph RAM    : " << hot_ram_mib << " MiB\n"
              << "    articles.db (on disk)  : " << toMiB(db_bytes) << " MiB\n\n"
              << "[3] Autocomplete Search (" << autocomplete_queries.size() << " queries):\n"
              << "    all     mean=" << search_stats.mean_ms << " ms | p50=" << search_stats.p50_ms
              << " ms | p95=" << search_stats.p95_ms << " ms | max=" << search_stats.max_ms
              << " ms\n"
              << "    prefix3 p50=" << prefix3_stats.p50_ms << " ms | p95=" << prefix3_stats.p95_ms
              << " ms | max=" << prefix3_stats.max_ms << " ms\n"
              << "    prefix6 p50=" << prefix6_stats.p50_ms << " ms | p95=" << prefix6_stats.p95_ms
              << " ms | max=" << prefix6_stats.max_ms << " ms\n"
              << "    exact   p50=" << exact_stats.p50_ms << " ms | p95=" << exact_stats.p95_ms
              << " ms | max=" << exact_stats.max_ms << " ms\n"
              << "    typo    p50=" << typo_stats.p50_ms << " ms | p95=" << typo_stats.p95_ms
              << " ms | max=" << typo_stats.max_ms << " ms\n\n"
              << "[4] Bidirectional Shortest Path (" << bfs_trial_count << " queries, "
              << bfs_lcc_trial_count << " LCC, " << bfs_found_count << " found, avg_hops="
              << (bfs_found_count > 0u
                      ? static_cast<double>(bfs_hop_sum) / static_cast<double>(bfs_found_count)
                      : 0.0)
              << "):\n"
              << "    all (mean=" << bfs_stats.mean_ms << " ms | p50=" << bfs_stats.p50_ms
              << " ms | p95=" << bfs_stats.p95_ms << " ms | max=" << bfs_stats.max_ms << " ms)\n"
              << "    lcc (mean=" << bfs_lcc_stats.mean_ms << " ms | p50=" << bfs_lcc_stats.p50_ms
              << " ms | p95=" << bfs_lcc_stats.p95_ms << " ms | max=" << bfs_lcc_stats.max_ms
              << " ms)\n\n"
              << "[5] 1-10 Hop Separation Wavefront (" << wave_seeds.size() << " seeds, avg_reach="
              << (wave_seeds.empty()
                      ? 0.0
                      : static_cast<double>(wave_reachable_sum) /
                            static_cast<double>(wave_seeds.size()))
              << ", max_reach=" << wave_reachable_max << "):\n"
              << "    mean=" << wave_stats.mean_ms << " ms | p50=" << wave_stats.p50_ms
              << " ms | p95=" << wave_stats.p95_ms << " ms | max=" << wave_stats.max_ms
              << " ms\n\n"
              << "[6] SQLite On-Demand Fetch (" << fetch_ok << '/' << fetch_trials << ", "
              << (static_cast<double>(fetched_html_bytes) / 1024.0) << " KiB HTML) & FTS5 ("
              << fts_terms.size() << " terms, " << fts_total_hits << " hits):\n"
              << "    fetchArticle: mean=" << fetch_stats.mean_ms << " ms | p95=" << fetch_stats.p95_ms
              << " ms | max=" << fetch_stats.max_ms << " ms\n"
              << "    searchFullText: mean=" << fts_stats.mean_ms << " ms | p95=" << fts_stats.p95_ms
              << " ms | max=" << fts_stats.max_ms << " ms\n\n"
              << "=== Section 6 Budget Summary ===\n"
              << std::left << std::setw(30) << "Metric" << std::setw(14) << "Budget"
              << std::setw(18) << "Measured" << "Status\n"
              << std::string(68, '-') << '\n'
              << std::setw(30) << "Cold Startup + Index Init"
              << std::setw(14) << "< 1000.0 ms"
              << std::setw(18) << std::format("{:.2f} ms", total_startup_ms)
              << (pass_startup ? "PASS" : "FAIL") << '\n'
              << std::setw(30) << "Hot Graph RAM Footprint"
              << std::setw(14) << "< 300.0 MiB"
              << std::setw(18) << std::format("{:.2f} MiB", hot_ram_mib)
              << (pass_ram ? "PASS" : "FAIL") << '\n'
              << std::setw(30) << "Autocomplete p95 Latency"
              << std::setw(14) << "< 2.00 ms"
              << std::setw(18) << std::format("{:.3f} ms", search_stats.p95_ms)
              << (pass_autocomplete ? "PASS" : "FAIL") << '\n'
              << std::setw(30) << "Bidirectional BFS p95"
              << std::setw(14) << "< 5.00 ms"
              << std::setw(18) << std::format("{:.3f} ms", bfs_stats.p95_ms)
              << (pass_bfs ? "PASS" : "FAIL") << '\n'
              << std::setw(30) << "1-10 Hop Wavefront p95"
              << std::setw(14) << "< 25.00 ms"
              << std::setw(18) << std::format("{:.3f} ms", wave_stats.p95_ms)
              << (pass_wavefront ? "PASS" : "FAIL") << '\n';

    if (opts.strict && !all_pass) {
        return 2;
    }
    return 0;
}
