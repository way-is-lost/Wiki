#include "etl/category_mapper.hpp"

#include "core/title_index.hpp"
#include "core/types.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <queue>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wiki::etl {

namespace {

constexpr std::uint16_t kUnvisitedDist = std::numeric_limits<std::uint16_t>::max();
constexpr std::uint16_t kMaxBfsDepth = 12u;

[[nodiscard]] std::string toAsciiLower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (const char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

[[nodiscard]] bool startsWithCaseInsensitive(std::string_view sv, std::string_view prefix) noexcept {
    if (sv.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0u; i < prefix.size(); ++i) {
        const auto ca = static_cast<unsigned char>(sv[i]);
        const auto cb = static_cast<unsigned char>(prefix[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string stripCategoryPrefix(std::string_view raw) {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == ':')) {
        raw.remove_prefix(1u);
    }
    if (startsWithCaseInsensitive(raw, "category:")) {
        raw.remove_prefix(9u);
    }
    return core::normalizeMediaWikiTitle(raw);
}

struct SeedGroup {
    std::uint8_t category_id = 0;
    std::span<const std::string_view> roots;
};

constexpr std::array<std::string_view, 8> kRootsGeo = {
    "Geography", "Places", "Countries", "Cities",
    "Continents", "Bodies of water", "Earth", "Landforms",
};
constexpr std::array<std::string_view, 5> kRootsPeople = {
    "People", "Living people", "Deaths", "Births", "Biography",
};
constexpr std::array<std::string_view, 9> kRootsScience = {
    "Science", "Nature", "Biology", "Physics",
    "Chemistry", "Astronomy", "Earth sciences", "Medicine", "Health",
};
constexpr std::array<std::string_view, 7> kRootsHistory = {
    "History", "Events", "Centuries", "Years",
    "Decades", "Ancient history", "World War",
};
constexpr std::array<std::string_view, 9> kRootsArts = {
    "The arts", "Arts", "Literature", "Books",
    "Visual arts", "Architecture", "Movies", "Film", "Television",
};
constexpr std::array<std::string_view, 5> kRootsMusic = {
    "Music", "Albums", "Songs", "Musicians", "Musical instruments",
};
constexpr std::array<std::string_view, 5> kRootsSports = {
    "Sports", "Games", "Olympics", "Football", "Athletes",
};
constexpr std::array<std::string_view, 7> kRootsSociety = {
    "Society", "Politics", "Government", "Law",
    "Economics", "Education", "Military",
};
constexpr std::array<std::string_view, 7> kRootsTech = {
    "Technology", "Computing", "Computer science", "Internet",
    "Software", "Engineering", "Inventions",
};
constexpr std::array<std::string_view, 6> kRootsMath = {
    "Mathematics", "Logic", "Numbers", "Geometry", "Algebra", "Statistics",
};
constexpr std::array<std::string_view, 8> kRootsPhil = {
    "Philosophy", "Religion", "Christianity", "Islam",
    "Buddhism", "Judaism", "Mythology", "Ethics",
};
constexpr std::array<std::string_view, 8> kRootsCulture = {
    "Culture", "Everyday life", "Food", "Drink",
    "Languages", "Holidays", "Humanities", "Entertainment",
};

constexpr std::array<SeedGroup, 12> kSubjectSeeds = {{
    {1u, kRootsGeo},
    {2u, kRootsPeople},
    {3u, kRootsScience},
    {4u, kRootsHistory},
    {5u, kRootsArts},
    {6u, kRootsMusic},
    {7u, kRootsSports},
    {8u, kRootsSociety},
    {9u, kRootsTech},
    {10u, kRootsMath},
    {11u, kRootsPhil},
    {12u, kRootsCulture},
}};

[[nodiscard]] bool isMaintenanceLower(std::string_view lower) noexcept {
    if (lower.empty()) {
        return true;
    }

    constexpr std::array<std::string_view, 25> kPrefixes = {
        "all articles",
        "all pages",
        "all redirects",
        "all stub",
        "all disambiguation",
        "articles ",
        "pages ",
        "wikipedia ",
        "wikipedia:",
        "wikiproject ",
        "cs1 ",
        "redirects ",
        "hidden categories",
        "tracking categories",
        "short description",
        "use dmy",
        "use mdy",
        "commons category",
        "webarchive",
        "good articles",
        "very good articles",
        "featured articles",
        "coord on wikidata",
        "coordinates on wikidata",
        "noindexed pages",
    };
    for (const std::string_view p : kPrefixes) {
        if (lower.starts_with(p)) {
            return true;
        }
    }

    if (lower == "stubs" || lower == "stub" || lower.ends_with(" stubs") ||
        lower.ends_with(" stub") || lower == "disambiguation pages" ||
        lower == "basic english 850 words" || lower == "voa special english words" ||
        lower == "complex pages") {
        return true;
    }

    if (lower.contains("webarchive") || lower.contains("hidden categories") ||
        lower.contains("commons category") || lower.contains("short description") ||
        lower.contains("wikidata") || lower.contains("tracking categories") ||
        lower.contains("maintenance categories") || lower.contains("disambiguation pages")) {
        return true;
    }

    return false;
}

[[nodiscard]] std::string extractCategoryRedirectTarget(std::string_view wikitext) {
    std::size_t pos = 0u;
    while (pos < wikitext.size() &&
           (wikitext[pos] == ' ' || wikitext[pos] == '\t' ||
            wikitext[pos] == '\r' || wikitext[pos] == '\n')) {
        ++pos;
    }
    if (!startsWithCaseInsensitive(wikitext.substr(pos), "#redirect")) {
        return {};
    }
    const std::size_t open = wikitext.find("[[", pos + 9u);
    if (open == std::string_view::npos) {
        return {};
    }
    const std::size_t close = wikitext.find("]]", open + 2u);
    if (close == std::string_view::npos) {
        return {};
    }
    std::string_view target = wikitext.substr(open + 2u, close - (open + 2u));
    if (const std::size_t bar = target.find('|'); bar != std::string_view::npos) {
        target = target.substr(0u, bar);
    }
    return stripCategoryPrefix(target);
}

[[nodiscard]] std::vector<std::string> extractParentCategories(std::string_view wikitext) {
    std::vector<std::string> parents;
    std::size_t pos = 0u;
    while (pos < wikitext.size()) {
        if (wikitext.substr(pos).starts_with("<!--")) {
            const std::size_t end_c = wikitext.find("-->", pos + 4u);
            pos = (end_c == std::string_view::npos) ? wikitext.size() : (end_c + 3u);
            continue;
        }
        const std::size_t open = wikitext.find("[[", pos);
        if (open == std::string_view::npos) {
            break;
        }
        const std::size_t close = wikitext.find("]]", open + 2u);
        if (close == std::string_view::npos) {
            break;
        }
        std::string_view inside = wikitext.substr(open + 2u, close - (open + 2u));
        while (!inside.empty() && (inside.front() == ' ' || inside.front() == '\t')) {
            inside.remove_prefix(1u);
        }
        if (startsWithCaseInsensitive(inside, "category:")) {
            inside.remove_prefix(9u);
            if (const std::size_t bar = inside.find('|'); bar != std::string_view::npos) {
                inside = inside.substr(0u, bar);
            }
            std::string norm = core::normalizeMediaWikiTitle(inside);
            if (!norm.empty()) {
                parents.push_back(std::move(norm));
            }
        }
        pos = close + 2u;
    }
    return parents;
}

struct KeywordRule {
    std::string_view token;
    std::uint8_t category_id;
};

constexpr auto kSingleTokenRules = std::to_array<KeywordRule>({
    // 1: Geography & Places
    {"geography", 1u}, {"geographic", 1u}, {"places", 1u}, {"country", 1u}, {"countries", 1u},
    {"city", 1u}, {"cities", 1u}, {"town", 1u}, {"towns", 1u}, {"village", 1u}, {"villages", 1u},
    {"continent", 1u}, {"continents", 1u}, {"supercontinents", 1u}, {"river", 1u}, {"rivers", 1u},
    {"lake", 1u}, {"lakes", 1u}, {"ocean", 1u}, {"oceans", 1u}, {"sea", 1u}, {"seas", 1u},
    {"mountain", 1u}, {"mountains", 1u}, {"island", 1u}, {"islands", 1u}, {"landform", 1u},
    {"landforms", 1u}, {"province", 1u}, {"provinces", 1u}, {"municipality", 1u},
    {"municipalities", 1u}, {"capital", 1u}, {"capitals", 1u}, {"prefecture", 1u},
    {"prefectures", 1u}, {"canton", 1u}, {"cantons", 1u}, {"county", 1u}, {"counties", 1u},
    {"district", 1u}, {"districts", 1u}, {"territory", 1u}, {"territories", 1u}, {"region", 1u},
    {"regions", 1u}, {"desert", 1u}, {"volcano", 1u}, {"volcanoes", 1u}, {"peninsula", 1u},
    {"bay", 1u}, {"strait", 1u}, {"airports", 1u}, {"monuments", 1u}, {"memorials", 1u},
    {"australia", 1u}, {"england", 1u}, {"france", 1u}, {"germany", 1u}, {"japan", 1u},
    {"russia", 1u}, {"greece", 1u}, {"chad", 1u}, {"alabama", 1u}, {"alaska", 1u},
    {"adelaide", 1u}, {"somerset", 1u},

    // 2: People & Biography
    {"people", 2u}, {"person", 2u}, {"biography", 2u}, {"biographies", 2u}, {"births", 2u},
    {"deaths", 2u}, {"actors", 2u}, {"actresses", 2u}, {"politicians", 2u}, {"writers", 2u},
    {"authors", 2u}, {"poets", 2u}, {"novelists", 2u}, {"scientists", 2u}, {"physicists", 2u},
    {"chemists", 2u}, {"biologists", 2u}, {"mathematicians", 2u}, {"astronomers", 2u},
    {"presidents", 2u}, {"monarchs", 2u}, {"kings", 2u}, {"queens", 2u}, {"emperors", 2u},
    {"royalty", 2u}, {"noble", 2u}, {"dictators", 2u}, {"governors", 2u}, {"senators", 2u},
    {"mayors", 2u}, {"philosophers", 2u}, {"engineers", 2u}, {"inventors", 2u}, {"painters", 2u},
    {"directors", 2u}, {"producers", 2u}, {"occupations", 2u}, {"peoples", 2u}, {"agnostics", 2u},

    // 3: Science & Nature
    {"science", 3u}, {"sciences", 3u}, {"nature", 3u}, {"biology", 3u}, {"physics", 3u},
    {"chemistry", 3u}, {"astronomy", 3u}, {"medicine", 3u}, {"health", 3u}, {"mammals", 3u},
    {"birds", 3u}, {"fish", 3u}, {"fishes", 3u}, {"reptiles", 3u}, {"amphibians", 3u},
    {"insects", 3u}, {"plants", 3u}, {"trees", 3u}, {"flowers", 3u}, {"fungi", 3u},
    {"animals", 3u}, {"species", 3u}, {"planets", 3u}, {"stars", 3u}, {"galaxies", 3u},
    {"constellations", 3u}, {"geology", 3u}, {"minerals", 3u}, {"diseases", 3u}, {"disorders", 3u},
    {"anatomy", 3u}, {"torso", 3u}, {"genetics", 3u}, {"genetic", 3u}, {"ecology", 3u},
    {"ecosystems", 3u}, {"molecules", 3u}, {"atoms", 3u}, {"acids", 3u}, {"alcohols", 3u},
    {"carbohydrates", 3u}, {"alloys", 3u}, {"metallurgy", 3u}, {"atmosphere", 3u},
    {"ethology", 3u}, {"quantum", 3u}, {"thermodynamics", 3u}, {"botany", 3u}, {"zoology", 3u},

    // 4: History
    {"history", 4u}, {"historical", 4u}, {"events", 4u}, {"century", 4u}, {"centuries", 4u},
    {"years", 4u}, {"decade", 4u}, {"decades", 4u}, {"ancient", 4u}, {"medieval", 4u},
    {"empire", 4u}, {"empires", 4u}, {"dynasty", 4u}, {"dynasties", 4u}, {"monarchies", 4u},
    {"war", 4u}, {"wars", 4u}, {"battle", 4u}, {"battles", 4u}, {"revolution", 4u},
    {"revolutions", 4u}, {"archaeology", 4u}, {"civilizations", 4u}, {"establishments", 4u},

    // 5: Arts & Literature
    {"arts", 5u}, {"literature", 5u}, {"books", 5u}, {"novel", 5u}, {"novels", 5u},
    {"poetry", 5u}, {"poems", 5u}, {"architecture", 5u}, {"movies", 5u}, {"film", 5u},
    {"films", 5u}, {"television", 5u}, {"paintings", 5u}, {"sculpture", 5u}, {"theatre", 5u},
    {"theater", 5u}, {"anime", 5u}, {"manga", 5u}, {"comics", 5u}, {"museums", 5u},

    // 6: Music
    {"music", 6u}, {"musical", 6u}, {"album", 6u}, {"albums", 6u}, {"song", 6u}, {"songs", 6u},
    {"musicians", 6u}, {"singers", 6u}, {"bands", 6u}, {"composers", 6u}, {"opera", 6u},
    {"jazz", 6u}, {"symphonies", 6u}, {"instruments", 6u}, {"guitars", 6u}, {"pianists", 6u},
    {"drummers", 6u}, {"rappers", 6u}, {"artists", 6u}, {"records", 6u},

    // 7: Sports & Games
    {"sport", 7u}, {"sports", 7u}, {"game", 7u}, {"games", 7u}, {"olympics", 7u},
    {"olympic", 7u}, {"football", 7u}, {"soccer", 7u}, {"basketball", 7u}, {"baseball", 7u},
    {"cricket", 7u}, {"tennis", 7u}, {"hockey", 7u}, {"athletes", 7u}, {"footballers", 7u},
    {"chess", 7u}, {"racing", 7u}, {"championships", 7u},

    // 8: Society & Politics
    {"society", 8u}, {"politics", 8u}, {"political", 8u}, {"government", 8u}, {"governments", 8u},
    {"law", 8u}, {"laws", 8u}, {"economics", 8u}, {"economy", 8u}, {"education", 8u},
    {"academic", 8u}, {"degrees", 8u}, {"universities", 8u}, {"schools", 8u}, {"military", 8u},
    {"elections", 8u}, {"crime", 8u}, {"organizations", 8u}, {"currencies", 8u}, {"treaties", 8u},
    {"parliament", 8u}, {"dictatorships", 8u}, {"communists", 8u}, {"advertising", 8u},

    // 9: Technology & Computing
    {"technology", 9u}, {"computing", 9u}, {"computer", 9u}, {"computers", 9u}, {"internet", 9u},
    {"software", 9u}, {"hardware", 9u}, {"engineering", 9u}, {"inventions", 9u}, {"programming", 9u},
    {"algorithms", 9u}, {"networks", 9u}, {"networking", 9u}, {"electronics", 9u}, {"aviation", 9u},
    {"spaceflight", 9u}, {"spacecraft", 9u}, {"telecommunications", 9u}, {"railways", 9u},
    {"tools", 9u}, {"machines", 9u}, {"vehicles", 9u}, {"aircraft", 9u}, {"websites", 9u},

    // 10: Mathematics & Logic
    {"mathematics", 10u}, {"mathematical", 10u}, {"math", 10u}, {"logic", 10u}, {"numbers", 10u},
    {"integers", 10u}, {"hyperoperations", 10u}, {"geometry", 10u}, {"algebra", 10u},
    {"statistics", 10u}, {"calculus", 10u}, {"theorems", 10u}, {"equations", 10u},
    {"probability", 10u}, {"topology", 10u},

    // 11: Philosophy & Religion
    {"philosophy", 11u}, {"philosophical", 11u}, {"secularism", 11u}, {"religion", 11u},
    {"religions", 11u}, {"religious", 11u}, {"christianity", 11u}, {"christian", 11u},
    {"islam", 11u}, {"islamic", 11u}, {"buddhism", 11u}, {"judaism", 11u}, {"hinduism", 11u},
    {"mythology", 11u}, {"ethics", 11u}, {"theology", 11u}, {"churches", 11u}, {"cathedrals", 11u},
    {"deities", 11u}, {"eschatology", 11u}, {"afterlife", 11u},

    // 12: Culture & Everyday Life
    {"culture", 12u}, {"cultural", 12u}, {"food", 12u}, {"foods", 12u}, {"drink", 12u},
    {"drinks", 12u}, {"cuisine", 12u}, {"cuisines", 12u}, {"language", 12u}, {"languages", 12u},
    {"linguistics", 12u}, {"abbreviations", 12u}, {"acronyms", 12u}, {"pronunciation", 12u},
    {"grammar", 12u}, {"letters", 12u}, {"holidays", 12u}, {"holiday", 12u}, {"festivals", 12u},
    {"humanities", 12u}, {"entertainment", 12u}, {"clothing", 12u}, {"fashion", 12u},
    {"months", 12u}, {"calendars", 12u}, {"folklore", 12u}, {"traditions", 12u},
});

[[nodiscard]] bool isYearNumberCategory(std::string_view lower_cat) noexcept {
    if (lower_cat.empty() || lower_cat.size() > 4u) {
        return false;
    }
    for (const char c : lower_cat) {
        if (std::isdigit(static_cast<unsigned char>(c)) == 0) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool isDecadeOrCenturyToken(std::string_view tok) noexcept {
    // Matches patterns like "1990s", "19th", "20th", "21st", "1st"
    if (tok.size() == 5u && tok.ends_with('s') &&
        std::isdigit(static_cast<unsigned char>(tok[0])) != 0 &&
        std::isdigit(static_cast<unsigned char>(tok[1])) != 0 &&
        std::isdigit(static_cast<unsigned char>(tok[2])) != 0 &&
        tok[3] == '0') {
        return true;
    }
    return false;
}

void scoreKeywordFallback(
    std::string_view lower_cat,
    std::array<double, core::kTopCategoryCount>& scores) noexcept {
    if (isYearNumberCategory(lower_cat)) {
        scores[4u] += 1.5;
        return;
    }

    // Check multi-word phrase anchors first.
    struct PhraseRule {
        std::string_view phrase;
        std::uint8_t category_id;
    };
    constexpr std::array<PhraseRule, 23> kPhrases = {{
        {"bodies of water", 1u},
        {"united states", 1u},
        {"south africa", 1u},
        {"living people", 2u},
        {"ethnic groups", 2u},
        {"earth sciences", 3u},
        {"physical quantity", 3u},
        {"functional groups", 3u},
        {"ancient history", 4u},
        {"world war", 4u},
        {"house of ", 4u},
        {"the arts", 5u},
        {"visual arts", 5u},
        {"musical instruments", 6u},
        {"video games", 7u},
        {"member states", 8u},
        {"air force", 8u},
        {"computer science", 9u},
        {"operating systems", 9u},
        {"everyday life", 12u},
        {"days of the year", 12u},
        {"parts of speech", 12u},
        {"figures of speech", 12u},
    }};
    for (const auto& pr : kPhrases) {
        if (lower_cat.contains(pr.phrase)) {
            scores[pr.category_id] += 2.0;
        }
    }

    // Tokenize strictly on ASCII non-alphanumeric separators to prevent substring false positives
    // such as matching "art" inside "earth" or "war" inside "software".
    std::size_t pos = 0u;
    while (pos < lower_cat.size()) {
        while (pos < lower_cat.size() &&
               std::isalnum(static_cast<unsigned char>(lower_cat[pos])) == 0) {
            ++pos;
        }
        if (pos >= lower_cat.size()) {
            break;
        }
        const std::size_t start = pos;
        while (pos < lower_cat.size() &&
               std::isalnum(static_cast<unsigned char>(lower_cat[pos])) != 0) {
            ++pos;
        }
        const std::string_view tok = lower_cat.substr(start, pos - start);
        for (const auto& rule : kSingleTokenRules) {
            if (tok == rule.token) {
                scores[rule.category_id] += 1.5;
            }
        }
        if (isDecadeOrCenturyToken(tok)) {
            scores[4u] += 1.0;
        }
    }
}

}  // namespace

struct CategoryMapper::Impl {
    std::unordered_map<std::string, std::uint32_t> key_to_idx;
    std::vector<std::string> idx_to_key;
    std::vector<std::vector<std::uint32_t>> parent_to_children;
    std::vector<std::uint8_t> node_top_cat;
    std::vector<std::uint16_t> node_dist;
    std::unordered_map<std::string, std::uint8_t> direct_seed_map;
    bool built = false;

    Impl() {
        for (const auto& group : kSubjectSeeds) {
            for (const std::string_view root : group.roots) {
                direct_seed_map.emplace(
                    toAsciiLower(core::normalizeMediaWikiTitle(root)),
                    group.category_id);
            }
        }
    }

    [[nodiscard]] std::uint32_t ensureNode(std::string_view lower_key) {
        if (const auto it = key_to_idx.find(std::string(lower_key)); it != key_to_idx.end()) {
            return it->second;
        }
        const auto idx = static_cast<std::uint32_t>(idx_to_key.size());
        std::string owned(lower_key);
        key_to_idx.emplace(owned, idx);
        idx_to_key.push_back(std::move(owned));
        parent_to_children.emplace_back();
        return idx;
    }
};

CategoryMapper::CategoryMapper() : impl_(std::make_unique<Impl>()) {}
CategoryMapper::~CategoryMapper() = default;
CategoryMapper::CategoryMapper(CategoryMapper&&) noexcept = default;
CategoryMapper& CategoryMapper::operator=(CategoryMapper&&) noexcept = default;

void CategoryMapper::addCategoryPage(
    std::string_view raw_category_title, std::string_view wikitext) {
    if (impl_ == nullptr) {
        return;
    }

    const std::string child_norm = stripCategoryPrefix(raw_category_title);
    const std::string child_key = toAsciiLower(child_norm);
    if (child_key.empty() || isMaintenanceLower(child_key)) {
        return;
    }

    impl_->built = false;
    const std::uint32_t child_idx = impl_->ensureNode(child_key);

    if (const std::string redir_norm = extractCategoryRedirectTarget(wikitext);
        !redir_norm.empty()) {
        const std::string redir_key = toAsciiLower(redir_norm);
        if (redir_key != child_key && !isMaintenanceLower(redir_key)) {
            const std::uint32_t parent_idx = impl_->ensureNode(redir_key);
            impl_->parent_to_children[parent_idx].push_back(child_idx);
        }
        return;
    }

    const std::vector<std::string> parents = extractParentCategories(wikitext);
    for (const std::string& p_norm : parents) {
        const std::string p_key = toAsciiLower(p_norm);
        if (p_key.empty() || p_key == child_key || isMaintenanceLower(p_key)) {
            continue;
        }
        const std::uint32_t parent_idx = impl_->ensureNode(p_key);
        impl_->parent_to_children[parent_idx].push_back(child_idx);
    }
}

void CategoryMapper::buildHierarchy() {
    if (impl_ == nullptr) {
        return;
    }

    for (const auto& group : kSubjectSeeds) {
        for (const std::string_view root : group.roots) {
            (void)impl_->ensureNode(toAsciiLower(core::normalizeMediaWikiTitle(root)));
        }
    }

    const std::size_t n = impl_->idx_to_key.size();
    impl_->node_top_cat.assign(n, 0u);
    impl_->node_dist.assign(n, kUnvisitedDist);

    // Sort and deduplicate children deterministically by lowercase category name.
    for (auto& children : impl_->parent_to_children) {
        std::ranges::sort(children, [&](std::uint32_t a, std::uint32_t b) noexcept {
            return impl_->idx_to_key[a] < impl_->idx_to_key[b];
        });
        const auto uniq = std::ranges::unique(children);
        children.erase(uniq.begin(), uniq.end());
    }

    std::queue<std::uint32_t> bfs_queue;
    for (const auto& group : kSubjectSeeds) {
        for (const std::string_view root : group.roots) {
            const std::string key = toAsciiLower(core::normalizeMediaWikiTitle(root));
            const auto it = impl_->key_to_idx.find(key);
            if (it == impl_->key_to_idx.end()) {
                continue;
            }
            const std::uint32_t idx = it->second;
            if (impl_->node_dist[idx] == kUnvisitedDist) {
                impl_->node_dist[idx] = 0u;
                impl_->node_top_cat[idx] = group.category_id;
                bfs_queue.push(idx);
            }
        }
    }

    while (!bfs_queue.empty()) {
        const std::uint32_t u = bfs_queue.front();
        bfs_queue.pop();

        const std::uint16_t d = impl_->node_dist[u];
        if (d >= kMaxBfsDepth) {
            continue;
        }
        const std::uint8_t top_cat = impl_->node_top_cat[u];
        for (const std::uint32_t v : impl_->parent_to_children[u]) {
            if (impl_->node_dist[v] == kUnvisitedDist) {
                impl_->node_dist[v] = static_cast<std::uint16_t>(d + 1u);
                impl_->node_top_cat[v] = top_cat;
                bfs_queue.push(v);
            }
        }
    }

    impl_->built = true;
}

bool CategoryMapper::isMaintenanceCategory(std::string_view normalized_cat) const noexcept {
    const std::string norm = stripCategoryPrefix(normalized_cat);
    const std::string lower = toAsciiLower(norm);
    return isMaintenanceLower(lower);
}

std::uint8_t CategoryMapper::classifyArticle(
    std::span<const std::string> cleaned_article_categories) const noexcept {
    if (impl_ == nullptr || cleaned_article_categories.empty()) {
        return 0u;
    }

    std::array<double, core::kTopCategoryCount> scores{};

    for (const std::string& raw_cat : cleaned_article_categories) {
        const std::string norm = stripCategoryPrefix(raw_cat);
        const std::string lower = toAsciiLower(norm);
        if (lower.empty() || isMaintenanceLower(lower)) {
            continue;
        }

        bool matched_bfs = false;
        if (impl_->built) {
            if (const auto it = impl_->key_to_idx.find(lower); it != impl_->key_to_idx.end()) {
                const std::uint32_t idx = it->second;
                const std::uint8_t cid = impl_->node_top_cat[idx];
                const std::uint16_t dist = impl_->node_dist[idx];
                if (cid > 0u && cid < core::kTopCategoryCount && dist != kUnvisitedDist) {
                    scores[cid] += 4.0 / (1.0 + static_cast<double>(dist));
                    matched_bfs = true;
                }
            }
        } else if (const auto seed_it = impl_->direct_seed_map.find(lower);
                   seed_it != impl_->direct_seed_map.end()) {
            scores[seed_it->second] += 4.0;
            matched_bfs = true;
        }

        if (!matched_bfs) {
            scoreKeywordFallback(lower, scores);
        }
    }

    std::uint8_t best_id = 0u;
    double best_score = 0.0;
    for (std::uint8_t cid = 1u; cid < core::kTopCategoryCount; ++cid) {
        if (scores[cid] > best_score) {
            best_score = scores[cid];
            best_id = cid;
        }
    }
    return best_id;
}

}  // namespace wiki::etl
