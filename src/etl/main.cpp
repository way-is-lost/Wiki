#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/structural_classifier.hpp"
#include "core/title_index.hpp"
#include "core/types.hpp"
#include "etl/category_mapper.hpp"
#include "etl/wikitext_converter.hpp"
#include "etl/xml_dump_reader.hpp"
#include "storage/article_database.hpp"

#ifdef _OPENMP
#include <omp.h>
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

struct TransparentStringHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

using StringSet = std::unordered_set<std::string, TransparentStringHash, std::equal_to<>>;

template <typename V>
using StringMap = std::unordered_map<std::string, V, TransparentStringHash, std::equal_to<>>;

struct CliOptions {
    std::filesystem::path input_path;
    std::filesystem::path output_dir = "data/processed";
    std::optional<std::size_t> limit;
    std::optional<int> threads;
    std::uint32_t layout_iters = 150u;
    std::uint32_t seed = 42u;
    bool show_help = false;
};

template <typename IntT>
[[nodiscard]] std::expected<IntT, std::string> parseUnsignedArg(
    std::string_view flag, std::string_view raw) {
    if (raw.empty()) {
        return std::unexpected(std::format("Empty value for {}", flag));
    }
    IntT val{};
    const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), val);
    if (ec != std::errc{} || ptr != raw.data() + raw.size()) {
        return std::unexpected(std::format("Invalid integer '{}' for {}", raw, flag));
    }
    return val;
}

void printUsage(std::string_view argv0) {
    std::cout
        << "Usage: " << argv0 << " --input <dump.xml|dump.xml.bz2> [options]\n"
        << "Options:\n"
        << "  --input <path>        Path to SimpleWiki XML or XML.BZ2 dump (required)\n"
        << "  --output-dir <dir>    Output directory (default: data/processed)\n"
        << "  --limit <N|all>       Max canonical ns=0 articles to index (default: all)\n"
        << "  --threads <K>         OpenMP worker threads for conversion and layout\n"
        << "  --layout-iters <M>    ForceAtlas2 iterations (default: 150)\n"
        << "  --seed <S>            Deterministic PRNG seed (default: 42)\n"
        << "  --help, -h            Show this help message\n";
}

[[nodiscard]] std::expected<CliOptions, std::string> parseCli(int argc, char* argv[]) {
    CliOptions opts;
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
        if (arg == "--input") {
            auto val = requireNext(arg);
            if (!val) {
                return std::unexpected(std::move(val.error()));
            }
            opts.input_path = std::filesystem::path(*val);
            continue;
        }
        if (arg == "--output-dir") {
            auto val = requireNext(arg);
            if (!val) {
                return std::unexpected(std::move(val.error()));
            }
            opts.output_dir = std::filesystem::path(*val);
            continue;
        }
        if (arg == "--limit") {
            auto val = requireNext(arg);
            if (!val) {
                return std::unexpected(std::move(val.error()));
            }
            if (*val == "all") {
                opts.limit.reset();
            } else {
                auto parsed = parseUnsignedArg<std::size_t>(arg, *val);
                if (!parsed) {
                    return std::unexpected(std::move(parsed.error()));
                }
                if (*parsed == 0u) {
                    return std::unexpected("--limit must be >= 1 or 'all'");
                }
                opts.limit = *parsed;
            }
            continue;
        }
        if (arg == "--threads") {
            auto val = requireNext(arg);
            if (!val) {
                return std::unexpected(std::move(val.error()));
            }
            auto parsed = parseUnsignedArg<std::uint32_t>(arg, *val);
            if (!parsed || *parsed == 0u ||
                *parsed > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
                return std::unexpected(std::format("Invalid thread count '{}'", *val));
            }
            opts.threads = static_cast<int>(*parsed);
            continue;
        }
        if (arg == "--layout-iters") {
            auto val = requireNext(arg);
            if (!val) {
                return std::unexpected(std::move(val.error()));
            }
            auto parsed = parseUnsignedArg<std::uint32_t>(arg, *val);
            if (!parsed || *parsed == 0u) {
                return std::unexpected(std::format("Invalid --layout-iters '{}'", *val));
            }
            opts.layout_iters = *parsed;
            continue;
        }
        if (arg == "--seed") {
            auto val = requireNext(arg);
            if (!val) {
                return std::unexpected(std::move(val.error()));
            }
            auto parsed = parseUnsignedArg<std::uint32_t>(arg, *val);
            if (!parsed) {
                return std::unexpected(std::move(parsed.error()));
            }
            opts.seed = *parsed;
            continue;
        }
        return std::unexpected(std::format("Unknown option: {}", arg));
    }

    if (opts.input_path.empty()) {
        return std::unexpected("Missing required --input <dump.xml|dump.xml.bz2> argument");
    }
    return opts;
}

[[nodiscard]] double elapsedSeconds(
    std::chrono::steady_clock::time_point start,
    std::chrono::steady_clock::time_point end) noexcept {
    return std::chrono::duration<double>(end - start).count();
}

}  // namespace

int main(int argc, char* argv[]) {
    const auto opts_res = parseCli(argc, argv);
    if (!opts_res) {
        std::cerr << "Error: " << opts_res.error() << '\n';
        printUsage(argc > 0 ? argv[0] : "wiki_etl");
        return 1;
    }
    const CliOptions& opts = *opts_res;
    if (opts.show_help) {
        printUsage(argc > 0 ? argv[0] : "wiki_etl");
        return 0;
    }

#ifdef _OPENMP
    if (opts.threads.has_value()) {
        omp_set_num_threads(*opts.threads);
    }
#endif

    const auto total_start = std::chrono::steady_clock::now();

    // -------------------------------------------------------------------------
    // Pass 1: Stream dump to discover canonical ns=0 articles, redirects, ns=14
    // -------------------------------------------------------------------------
    const auto pass1_start = std::chrono::steady_clock::now();

    std::vector<std::string> canonical_titles;
    if (opts.limit.has_value()) {
        canonical_titles.reserve(std::min<std::size_t>(*opts.limit, 500000u));
    }
    StringSet canonical_set;
    StringMap<std::string> raw_redirects;
    wiki::etl::CategoryMapper category_mapper;
    std::uint64_t pass1_pages_seen = 0u;
    std::uint64_t category_pages_seen = 0u;

    const auto pass1_res = wiki::etl::streamWikiDump(
        opts.input_path,
        [&](wiki::etl::RawWikiPage&& page) -> bool {
            ++pass1_pages_seen;
            if (pass1_pages_seen % 100000u == 0u) {
                std::cout << "[Pass 1] Scanned " << pass1_pages_seen << " pages ("
                          << canonical_titles.size() << " canonical articles, "
                          << raw_redirects.size() << " redirects)..." << std::endl;
            }
            if (page.ns == 14) {
                ++category_pages_seen;
                category_mapper.addCategoryPage(page.title, page.text);
                return true;
            }
            if (page.ns != 0) {
                return true;
            }

            std::string norm_title = wiki::core::normalizeMediaWikiTitle(page.title);
            if (norm_title.empty()) {
                return true;
            }

            std::string redir_target = !page.redirect_target.empty()
                                           ? wiki::core::normalizeMediaWikiTitle(page.redirect_target)
                                           : wiki::etl::extractRedirectFromWikitext(page.text);

            if (!redir_target.empty()) {
                if (!canonical_set.contains(norm_title)) {
                    raw_redirects.try_emplace(std::move(norm_title), std::move(redir_target));
                }
                return true;
            }

            if (canonical_set.insert(norm_title).second) {
                if (const auto redir_it = raw_redirects.find(norm_title);
                    redir_it != raw_redirects.end()) {
                    raw_redirects.erase(redir_it);
                }
                canonical_titles.push_back(std::move(norm_title));
                if (opts.limit.has_value() && canonical_titles.size() >= *opts.limit) {
                    return false;
                }
            }
            return true;
        });

    if (!pass1_res) {
        std::cerr << "Pass 1 failed: " << pass1_res.error() << '\n';
        return 1;
    }
    if (canonical_titles.empty()) {
        std::cerr << "Pass 1 error: no canonical ns=0 articles found in dump\n";
        return 1;
    }
    if (canonical_titles.size() >= static_cast<std::size_t>(wiki::core::kInvalidDocId)) {
        std::cerr << "Pass 1 error: article count exceeds 32-bit DocId range\n";
        return 1;
    }

    std::ranges::sort(canonical_titles);
    const auto uniq_titles = std::ranges::unique(canonical_titles);
    canonical_titles.erase(uniq_titles.begin(), uniq_titles.end());

    const auto node_count = static_cast<std::uint32_t>(canonical_titles.size());

    std::unordered_map<std::string_view, wiki::core::DocId> title_to_id;
    title_to_id.reserve(node_count);
    std::vector<std::uint32_t> title_offsets;
    title_offsets.reserve(static_cast<std::size_t>(node_count) + 1u);
    std::vector<char> title_blob;
    title_blob.reserve(static_cast<std::size_t>(node_count) * 20u);

    title_offsets.push_back(0u);
    for (wiki::core::DocId id = 0u; id < node_count; ++id) {
        const std::string& t = canonical_titles[id];
        title_to_id.emplace(std::string_view(t), id);
        title_blob.insert(title_blob.end(), t.begin(), t.end());
        title_offsets.push_back(static_cast<std::uint32_t>(title_blob.size()));
    }

    // Resolve redirect chains up to depth 16 with explicit cycle protection.
    constexpr std::size_t kMaxRedirectDepth = 16u;
    StringMap<wiki::core::DocId> resolved_redirects;
    resolved_redirects.reserve(raw_redirects.size());
    std::uint64_t redirect_cycles_or_dangling = 0u;

    for (const auto& [src, first_hop] : raw_redirects) {
        std::array<std::string_view, kMaxRedirectDepth + 1u> visited{};
        visited[0] = src;
        std::string_view cur = first_hop;
        wiki::core::DocId resolved_id = wiki::core::kInvalidDocId;

        for (std::size_t depth = 0u; depth < kMaxRedirectDepth; ++depth) {
            if (const auto tit = title_to_id.find(cur); tit != title_to_id.end()) {
                resolved_id = tit->second;
                break;
            }
            bool cycle = false;
            for (std::size_t v = 0u; v <= depth; ++v) {
                if (visited[v] == cur) {
                    cycle = true;
                    break;
                }
            }
            if (cycle) {
                break;
            }
            visited[depth + 1u] = cur;
            const auto rit = raw_redirects.find(cur);
            if (rit == raw_redirects.end()) {
                break;
            }
            cur = rit->second;
        }

        if (resolved_id != wiki::core::kInvalidDocId) {
            resolved_redirects.emplace(src, resolved_id);
        } else {
            ++redirect_cycles_or_dangling;
        }
    }

    category_mapper.buildHierarchy();
    const auto pass1_end = std::chrono::steady_clock::now();

    const wiki::etl::RedirectResolver resolver{
        .resolve_target = [&](std::string_view norm_title) -> wiki::core::DocId {
            if (const auto tit = title_to_id.find(norm_title); tit != title_to_id.end()) {
                return tit->second;
            }
            if (const auto rit = resolved_redirects.find(norm_title);
                rit != resolved_redirects.end()) {
                return rit->second;
            }
            return wiki::core::kInvalidDocId;
        },
    };

    // -------------------------------------------------------------------------
    // Pass 2: Convert body wikitext, extract links, populate SQLite articles.db
    // -------------------------------------------------------------------------
    const auto pass2_start = std::chrono::steady_clock::now();

    std::error_code dir_ec;
    std::filesystem::create_directories(opts.output_dir, dir_ec);
    if (dir_ec) {
        std::cerr << "Failed to create output directory '" << opts.output_dir.string()
                  << "': " << dir_ec.message() << '\n';
        return 1;
    }

    wiki::storage::ArticleDatabase db;
    if (auto open_res = db.createAndOpen(opts.output_dir / "articles.db"); !open_res) {
        std::cerr << "Failed to create articles.db: " << open_res.error() << '\n';
        return 1;
    }

    if (auto tx_res = db.beginTransaction(); !tx_res) {
        std::cerr << "Failed to begin SQLite transaction: " << tx_res.error() << '\n';
        return 1;
    }

    wiki::core::CsrBuilder csr_builder(node_count);
    csr_builder.reserveEdges(static_cast<std::size_t>(node_count) * 16u);
    std::vector<wiki::core::NodeMeta> metas(node_count);
    std::vector<std::uint8_t> processed(node_count, 0u);
    std::size_t remaining = node_count;

    struct PendingArticle {
        wiki::core::DocId doc_id = wiki::core::kInvalidDocId;
        std::string text;
    };
    struct ConvertedBatchItem {
        wiki::etl::ConvertedArticle converted;
        std::uint8_t primary_cat = 0u;
    };

    constexpr std::size_t kConvertBatchSize = 256u;
    constexpr std::size_t kSqliteCommitBatch = 2500u;
    std::vector<PendingArticle> pending_batch;
    pending_batch.reserve(kConvertBatchSize);
    std::size_t uncommitted_rows = 0u;
    std::size_t pass2_converted = 0u;
    std::size_t next_pass2_report = 25000u;
    std::string db_error;

    auto flushBatch = [&]() -> bool {
        if (pending_batch.empty()) {
            return true;
        }
        const std::size_t bsize = pending_batch.size();
        std::vector<ConvertedBatchItem> converted_batch(bsize);

        const std::ptrdiff_t s_bsize = static_cast<std::ptrdiff_t>(bsize);
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16)
#endif
        for (std::ptrdiff_t si = 0; si < s_bsize; ++si) {
            const std::size_t idx = static_cast<std::size_t>(si);
            const wiki::core::DocId id = pending_batch[idx].doc_id;
            converted_batch[idx].converted = wiki::etl::convertSimpleWikiArticle(
                canonical_titles[id], pending_batch[idx].text, resolver);
            converted_batch[idx].primary_cat =
                category_mapper.classifyArticle(converted_batch[idx].converted.raw_categories);
        }

        for (std::size_t idx = 0u; idx < bsize; ++idx) {
            const wiki::core::DocId id = pending_batch[idx].doc_id;
            const wiki::etl::ConvertedArticle& conv = converted_batch[idx].converted;

            if (conv.had_raw_links) {
                csr_builder.markHadRawLinks(id);
            }
            for (const wiki::core::DocId target_id : conv.resolved_targets) {
                csr_builder.addRawEdge(id, target_id);
            }

            metas[id].flags = conv.flags;
            metas[id].primary_category_id = converted_batch[idx].primary_cat;

            const auto ins_res = db.insertArticle(wiki::storage::ArticleInsertInput{
                .doc_id = id,
                .title = canonical_titles[id],
                .html_body = conv.html_body,
                .plain_text = conv.plain_text,
                .toc_json = conv.toc_json,
                .categories_json = conv.categories_json,
                .raw_categories = conv.raw_categories,
            });
            if (!ins_res) {
                db_error = ins_res.error();
                return false;
            }

            ++uncommitted_rows;
            if (uncommitted_rows >= kSqliteCommitBatch) {
                if (auto c_res = db.commitTransaction(); !c_res) {
                    db_error = c_res.error();
                    return false;
                }
                if (auto b_res = db.beginTransaction(); !b_res) {
                    db_error = b_res.error();
                    return false;
                }
                uncommitted_rows = 0u;
            }
        }

        pending_batch.clear();
        pass2_converted += bsize;
        while (pass2_converted >= next_pass2_report) {
            std::cout << "[Pass 2] Converted "
                      << std::min(pass2_converted, static_cast<std::size_t>(node_count))
                      << '/' << node_count << " articles..." << std::endl;
            next_pass2_report += 25000u;
        }
        return true;
    };

    const auto pass2_res = wiki::etl::streamWikiDump(
        opts.input_path,
        [&](wiki::etl::RawWikiPage&& page) -> bool {
            if (page.ns != 0) {
                return true;
            }
            if (!page.redirect_target.empty() ||
                !wiki::etl::extractRedirectFromWikitext(page.text).empty()) {
                return true;
            }
            const std::string norm_title = wiki::core::normalizeMediaWikiTitle(page.title);
            const auto tit = title_to_id.find(std::string_view(norm_title));
            if (tit == title_to_id.end()) {
                return true;
            }
            const wiki::core::DocId id = tit->second;
            if (processed[id] != 0u) {
                return true;
            }
            processed[id] = 1u;
            --remaining;

            pending_batch.push_back(PendingArticle{id, std::move(page.text)});
            if (pending_batch.size() >= kConvertBatchSize) {
                if (!flushBatch()) {
                    return false;
                }
            }
            return remaining > 0u;
        });

    if (!pass2_res) {
        std::cerr << "Pass 2 streaming failed: " << pass2_res.error() << '\n';
        return 1;
    }
    if (!db_error.empty() || !flushBatch()) {
        std::cerr << "Pass 2 SQLite insertion failed: " << db_error << '\n';
        return 1;
    }
    if (auto c_res = db.commitTransaction(); !c_res) {
        std::cerr << "Failed to commit final SQLite transaction: " << c_res.error() << '\n';
        return 1;
    }

    const auto pass2_end = std::chrono::steady_clock::now();

    // -------------------------------------------------------------------------
    // Pass 3: CSR build, structural classification, PageRank, Louvain, layout
    // -------------------------------------------------------------------------
    std::cout << "[Stage 3] Building CSR & classifying structural classes ("
              << node_count << " nodes)..." << std::endl;
    const auto csr_start = std::chrono::steady_clock::now();
    const wiki::core::CsrBuildResult csr = csr_builder.build();
    const wiki::core::ClassificationOutput cls = wiki::core::classifyGraphStructure(
        csr.node_count,
        csr.out_row_ptr,
        csr.out_col_idx,
        csr.in_row_ptr,
        csr.in_col_idx,
        csr.had_raw_links);
    const auto csr_end = std::chrono::steady_clock::now();

    std::cout << "[Stage 3] Computing PageRank (" << csr.edge_count << " edges)..." << std::endl;
    const auto pr_start = std::chrono::steady_clock::now();
    const std::vector<float> pagerank = wiki::core::computePageRank(
        csr.node_count, csr.out_row_ptr, csr.out_col_idx);
    const auto pr_end = std::chrono::steady_clock::now();

    std::cout << "[Stage 3] Detecting communities (Louvain/Leiden)..." << std::endl;
    const auto comm_start = std::chrono::steady_clock::now();
    const wiki::core::CommunityResult comms = wiki::core::detectCommunities(
        csr.node_count, csr.out_row_ptr, csr.out_col_idx, opts.seed);
    const auto comm_end = std::chrono::steady_clock::now();

    std::array<std::uint32_t, wiki::core::kTopCategoryCount> category_counts{};
    for (wiki::core::DocId u = 0u; u < node_count; ++u) {
        metas[u].in_degree = csr.in_row_ptr[static_cast<std::size_t>(u) + 1u] - csr.in_row_ptr[u];
        metas[u].out_degree = csr.out_row_ptr[static_cast<std::size_t>(u) + 1u] - csr.out_row_ptr[u];
        metas[u].pagerank_score = pagerank[u];
        metas[u].community_id = comms.community_ids[u];
        metas[u].structural_class = static_cast<std::uint8_t>(cls.classes[u]);
        if (cls.in_lcc[u] != 0u) {
            metas[u].flags |= wiki::core::NodeFlags::kInLargestComponent;
        }
        const std::uint8_t cid = metas[u].primary_category_id;
        if (cid < wiki::core::kTopCategoryCount) {
            ++category_counts[cid];
        }
    }

    std::cout << "[Stage 3] Computing ForceAtlas2 2D layout ("
              << opts.layout_iters << " iters)..." << std::endl;
    const auto layout_start = std::chrono::steady_clock::now();
    wiki::core::LayoutParams layout_params;
    layout_params.iterations = opts.layout_iters;
    layout_params.seed = opts.seed;
    const std::vector<wiki::core::Vec2f> coords = wiki::core::computeGlobalLayout(
        csr.node_count, csr.out_row_ptr, csr.out_col_idx, metas, layout_params);
    const auto layout_end = std::chrono::steady_clock::now();

    std::cout << "[Stage 4] Writing graph.bin, layout.bin & rebuilding FTS5 index..." << std::endl;
    const auto write_start = std::chrono::steady_clock::now();
    const std::vector<wiki::core::DocId> sorted_title_order =
        wiki::core::buildSortedTitleOrder(csr.node_count, title_offsets, title_blob);

    const wiki::core::GraphWriteInput graph_in{
        .node_count = csr.node_count,
        .edge_count = csr.edge_count,
        .out_row_ptr = csr.out_row_ptr,
        .out_col_idx = csr.out_col_idx,
        .in_row_ptr = csr.in_row_ptr,
        .in_col_idx = csr.in_col_idx,
        .node_meta = metas,
        .title_offsets = title_offsets,
        .title_blob = title_blob,
        .sorted_title_order = sorted_title_order,
    };

    const auto graph_write_res =
        wiki::core::writeGraphFile(opts.output_dir / "graph.bin", graph_in);
    if (!graph_write_res) {
        std::cerr << "Failed to write graph.bin: " << graph_write_res.error() << '\n';
        return 1;
    }

    const auto layout_write_res = wiki::core::writeLayoutFile(
        opts.output_dir / "layout.bin", coords, *graph_write_res, 1u);
    if (!layout_write_res) {
        std::cerr << "Failed to write layout.bin: " << layout_write_res.error() << '\n';
        return 1;
    }

    if (auto top_res = db.writeTopCategories(); !top_res) {
        std::cerr << "Failed to write top categories: " << top_res.error() << '\n';
        return 1;
    }
    if (auto fts_res = db.rebuildFtsIndex(); !fts_res) {
        std::cerr << "Failed to rebuild FTS5 index: " << fts_res.error() << '\n';
        return 1;
    }

    const std::array<std::pair<std::string_view, std::string>, 8> metadata_rows = {{
        {"corpus", "simplewiki"},
        {"source_dump", opts.input_path.filename().string()},
        {"node_count", std::to_string(csr.node_count)},
        {"edge_count", std::to_string(csr.edge_count)},
        {"lcc_size", std::to_string(cls.stats.lcc_size)},
        {"community_count", std::to_string(comms.community_count)},
        {"graph_checksum", std::format("{:016x}", *graph_write_res)},
        {"seed", std::to_string(opts.seed)},
    }};
    for (const auto& [k, v] : metadata_rows) {
        if (auto m_res = db.setMetadata(k, v); !m_res) {
            std::cerr << "Failed to set metadata '" << k << "': " << m_res.error() << '\n';
            return 1;
        }
    }
    db.close();
    const auto write_end = std::chrono::steady_clock::now();

    // -------------------------------------------------------------------------
    // Summary Report
    // -------------------------------------------------------------------------
    std::cout << "\n=== SimpleWiki ETL Summary ===\n"
              << "Output Dir        : " << opts.output_dir.string() << '\n'
              << "Pages Scanned (P1): " << pass1_pages_seen
              << " (ns=14 categories: " << category_pages_seen << ")\n"
              << "Nodes (Canonical) : " << csr.node_count << '\n'
              << "Edges (Deduped)   : " << csr.edge_count << '\n'
              << "Redirects Resolved: " << resolved_redirects.size()
              << " (dangling/cyclic: " << redirect_cycles_or_dangling << ")\n"
              << "Weak Components   : " << cls.stats.weak_component_count
              << " | LCC Size: " << cls.stats.lcc_size << '\n'
              << "Communities       : " << comms.community_count
              << " | Modularity: " << std::fixed << std::setprecision(4) << comms.modularity << '\n'
              << "Graph Checksum    : 0x" << std::format("{:016x}", *graph_write_res) << '\n';

    std::cout << "\nStructural Classes:\n";
    for (std::size_t i = 0u; i < wiki::core::kStructuralClassCount; ++i) {
        const auto s_cls = static_cast<wiki::core::StructuralClass>(i);
        std::cout << "  " << std::left << std::setw(24)
                  << wiki::core::structuralClassName(s_cls) << ": "
                  << cls.stats.class_counts[i] << '\n';
    }

    std::cout << "\nTop Categories:\n";
    for (std::uint8_t cid = 0u; cid < wiki::core::kTopCategoryCount; ++cid) {
        std::cout << "  " << std::left << std::setw(24)
                  << wiki::core::categoryName(cid) << ": "
                  << category_counts[cid] << '\n';
    }

    std::cout << "\nStage Timings (s):\n"
              << std::fixed << std::setprecision(3)
              << "  Pass 1 (Discovery & Redirects): " << elapsedSeconds(pass1_start, pass1_end) << '\n'
              << "  Pass 2 (Wikitext & SQLite)    : " << elapsedSeconds(pass2_start, pass2_end) << '\n'
              << "  CSR & Structural Classify     : " << elapsedSeconds(csr_start, csr_end) << '\n'
              << "  PageRank                      : " << elapsedSeconds(pr_start, pr_end) << '\n'
              << "  Community Detection           : " << elapsedSeconds(comm_start, comm_end) << '\n'
              << "  ForceAtlas2 Layout            : " << elapsedSeconds(layout_start, layout_end) << '\n'
              << "  Binary & FTS5 Finalize        : " << elapsedSeconds(write_start, write_end) << '\n'
              << "  Total                         : " << elapsedSeconds(total_start, write_end) << '\n';

    return 0;
}
