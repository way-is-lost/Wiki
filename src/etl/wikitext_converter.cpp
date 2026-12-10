#include "etl/wikitext_converter.hpp"

#include "core/title_index.hpp"
#include "core/types.hpp"
#include "etl/category_mapper.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wiki::etl {

namespace {

[[nodiscard]] const CategoryMapper& maintenanceChecker() {
    static const CategoryMapper kMapper;
    return kMapper;
}

[[nodiscard]] constexpr bool isAsciiSpace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] std::string toAsciiLower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (const char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

[[nodiscard]] std::string_view trimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && isAsciiSpace(sv.front())) {
        sv.remove_prefix(1u);
    }
    while (!sv.empty() && isAsciiSpace(sv.back())) {
        sv.remove_suffix(1u);
    }
    return sv;
}

[[nodiscard]] bool startsWithCaseInsensitive(std::string_view sv, std::string_view prefix) noexcept {
    if (sv.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0u; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(sv[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool containsCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    for (std::size_t i = 0u; i + needle.size() <= haystack.size(); ++i) {
        if (startsWithCaseInsensitive(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::size_t findCaseInsensitive(
    std::string_view haystack, std::string_view needle, std::size_t from) noexcept {
    if (needle.empty() || from > haystack.size() || haystack.size() - from < needle.size()) {
        return std::string_view::npos;
    }
    for (std::size_t i = from; i + needle.size() <= haystack.size(); ++i) {
        if (startsWithCaseInsensitive(haystack.substr(i, needle.size()), needle)) {
            return i;
        }
    }
    return std::string_view::npos;
}

void appendHtmlEscaped(std::string& out, std::string_view text) {
    out.reserve(out.size() + text.size());
    for (const char c : text) {
        switch (c) {
            case '&':
                out.append("&amp;");
                break;
            case '<':
                out.append("&lt;");
                break;
            case '>':
                out.append("&gt;");
                break;
            case '"':
                out.append("&quot;");
                break;
            default:
                out.push_back(c);
                break;
        }
    }
}

void appendPlainTextWord(std::string& plain, std::string_view chunk) {
    for (const char c : chunk) {
        if (isAsciiSpace(c)) {
            if (!plain.empty() && plain.back() != ' ' && plain.back() != '\n') {
                plain.push_back(' ');
            }
        } else {
            plain.push_back(c);
        }
    }
}

void ensurePlainNewline(std::string& plain) {
    while (!plain.empty() && plain.back() == ' ') {
        plain.pop_back();
    }
    if (!plain.empty() && plain.back() != '\n') {
        plain.push_back('\n');
    }
}

[[nodiscard]] std::string slugifyAnchor(
    std::string_view heading, std::unordered_set<std::string>& used_ids) {
    std::string base;
    base.reserve(heading.size());
    bool last_dash = false;
    for (const char c : heading) {
        const auto uch = static_cast<unsigned char>(c);
        if (std::isalnum(uch) != 0) {
            base.push_back(static_cast<char>(std::tolower(uch)));
            last_dash = false;
        } else if (!base.empty() && !last_dash) {
            base.push_back('-');
            last_dash = true;
        }
    }
    while (!base.empty() && base.back() == '-') {
        base.pop_back();
    }
    if (base.empty()) {
        base = "section";
    }

    std::string candidate = base;
    std::uint32_t suffix = 2u;
    while (used_ids.contains(candidate)) {
        candidate = std::format("{}_{}", base, suffix++);
    }
    used_ids.insert(candidate);
    return candidate;
}

// Strips <!-- ... -->, <ref ...>...</ref>, <ref .../>, <templatestyles .../>,
// <indicator ...>...</indicator>, <gallery ...>...</gallery>, and __MAGIC__ words.
[[nodiscard]] std::string stripCommentsAndRefs(std::string_view raw, bool& found_disambig_magic) {
    std::string out;
    out.reserve(raw.size());
    std::size_t pos = 0u;

    while (pos < raw.size()) {
        if (raw[pos] == '\r') {
            ++pos;
            continue;
        }

        if (raw.substr(pos).starts_with("<!--")) {
            const std::size_t end_c = raw.find("-->", pos + 4u);
            pos = (end_c == std::string_view::npos) ? raw.size() : (end_c + 3u);
            continue;
        }

        if (raw[pos] == '<') {
            auto stripPairedTag = [&](std::string_view tag_name) -> bool {
                const std::size_t open_len = 1u + tag_name.size();
                if (pos + open_len > raw.size() ||
                    !startsWithCaseInsensitive(raw.substr(pos + 1u, tag_name.size()), tag_name)) {
                    return false;
                }
                const char next_ch = (pos + open_len < raw.size()) ? raw[pos + open_len] : '\0';
                if (next_ch != '>' && next_ch != '/' && !isAsciiSpace(next_ch)) {
                    return false;
                }
                const std::size_t tag_end = raw.find('>', pos + open_len);
                if (tag_end == std::string_view::npos) {
                    pos = raw.size();
                    return true;
                }
                // Self-closing <tag .../>
                if (tag_end > pos && raw[tag_end - 1u] == '/') {
                    pos = tag_end + 1u;
                    return true;
                }
                const std::string close_pat = std::format("</{}>", tag_name);
                const std::size_t close_pos = findCaseInsensitive(raw, close_pat, tag_end + 1u);
                if (close_pos == std::string_view::npos) {
                    pos = tag_end + 1u;
                } else {
                    pos = close_pos + close_pat.size();
                }
                return true;
            };

            if (stripPairedTag("ref") || stripPairedTag("templatestyles") ||
                stripPairedTag("indicator") || stripPairedTag("gallery") ||
                stripPairedTag("noinclude")) {
                continue;
            }
        }

        if (raw.substr(pos).starts_with("__")) {
            const std::size_t end_magic = raw.find("__", pos + 2u);
            if (end_magic != std::string_view::npos && end_magic - pos <= 24u) {
                const std::string_view magic = raw.substr(pos + 2u, end_magic - (pos + 2u));
                const std::string lower_magic = toAsciiLower(magic);
                if (lower_magic == "disambig") {
                    found_disambig_magic = true;
                }
                if (lower_magic == "notoc" || lower_magic == "toc" ||
                    lower_magic == "forcetoc" || lower_magic == "noeditsection" ||
                    lower_magic == "hiddencat" || lower_magic == "disambig" ||
                    lower_magic == "index" || lower_magic == "noindex") {
                    pos = end_magic + 2u;
                    continue;
                }
            }
        }

        out.push_back(raw[pos]);
        ++pos;
    }

    return out;
}

// Finds matching `}}` for a `{{` starting at `open_pos`, respecting nested `{{...}}` and `[[...]]`.
[[nodiscard]] std::size_t findMatchingBraces(std::string_view s, std::size_t open_pos) noexcept {
    std::size_t depth = 0u;
    std::size_t bracket_depth = 0u;
    std::size_t pos = open_pos;
    while (pos + 1u < s.size()) {
        if (s[pos] == '[' && s[pos + 1u] == '[') {
            ++bracket_depth;
            pos += 2u;
            continue;
        }
        if (s[pos] == ']' && s[pos + 1u] == ']') {
            if (bracket_depth > 0u) {
                --bracket_depth;
            }
            pos += 2u;
            continue;
        }
        if (s[pos] == '{' && s[pos + 1u] == '{') {
            ++depth;
            pos += 2u;
            continue;
        }
        if (s[pos] == '}' && s[pos + 1u] == '}') {
            if (depth > 0u) {
                --depth;
                if (depth == 0u) {
                    return pos;
                }
            }
            pos += 2u;
            continue;
        }
        ++pos;
    }
    return std::string_view::npos;
}

// Finds matching `]]` for a `[[` starting at `open_pos`, respecting nested `[[...]]`.
[[nodiscard]] std::size_t findMatchingBrackets(std::string_view s, std::size_t open_pos) noexcept {
    std::size_t depth = 0u;
    std::size_t pos = open_pos;
    while (pos + 1u < s.size()) {
        if (s[pos] == '[' && s[pos + 1u] == '[') {
            ++depth;
            pos += 2u;
            continue;
        }
        if (s[pos] == ']' && s[pos + 1u] == ']') {
            if (depth > 0u) {
                --depth;
                if (depth == 0u) {
                    return pos;
                }
            }
            pos += 2u;
            continue;
        }
        ++pos;
    }
    return std::string_view::npos;
}

[[nodiscard]] std::string normalizeTemplateName(std::string_view raw_name) {
    raw_name = trimAscii(raw_name);
    if (startsWithCaseInsensitive(raw_name, "template:")) {
        raw_name = trimAscii(raw_name.substr(9u));
    }
    std::string out;
    out.reserve(raw_name.size());
    bool pending_space = false;
    for (const char c : raw_name) {
        if (c == '_' || isAsciiSpace(c)) {
            if (!out.empty()) {
                pending_space = true;
            }
        } else {
            if (pending_space) {
                out.push_back(' ');
                pending_space = false;
            }
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    return out;
}

[[nodiscard]] bool isDisambiguationTemplateName(std::string_view name) noexcept {
    return name.starts_with("disambig") || name == "dab" || name == "hndis" ||
           name.starts_with("hndis ") || name == "geodis" || name == "numberdis" ||
           name == "surname" || name == "given name" || name.ends_with(" disambiguation");
}

[[nodiscard]] bool detectDisambiguationTemplates(std::string_view cleaned_wikitext) {
    std::size_t pos = 0u;
    while (pos < cleaned_wikitext.size()) {
        const std::size_t open = cleaned_wikitext.find("{{", pos);
        if (open == std::string_view::npos) {
            break;
        }
        if (open + 2u < cleaned_wikitext.size() && cleaned_wikitext[open + 2u] == '{') {
            pos = open + 3u;
            continue;
        }
        const std::size_t bar = cleaned_wikitext.find('|', open + 2u);
        const std::size_t close = cleaned_wikitext.find("}}", open + 2u);
        if (close == std::string_view::npos) {
            break;
        }
        const std::size_t name_end = std::min(bar, close);
        const std::string tname =
            normalizeTemplateName(cleaned_wikitext.substr(open + 2u, name_end - (open + 2u)));
        if (isDisambiguationTemplateName(tname)) {
            return true;
        }
        pos = open + 2u;
    }
    return false;
}

[[nodiscard]] bool isMediaLinkTarget(std::string_view target_trimmed) noexcept {
    return startsWithCaseInsensitive(target_trimmed, "file:") ||
           startsWithCaseInsensitive(target_trimmed, "image:") ||
           startsWithCaseInsensitive(target_trimmed, "media:");
}

// Extracts [[Category:...]] and strips [[File:...]]/[[Image:...]]/[[Media:...]]
// anywhere in comment-stripped wikitext (including multi-line blocks) before line splitting.
[[nodiscard]] std::string extractAndStripCategories(
    std::string_view cleaned_wikitext,
    std::vector<std::string>& out_categories) {
    std::string body;
    body.reserve(cleaned_wikitext.size());
    std::unordered_set<std::string> seen;
    const CategoryMapper& mapper = maintenanceChecker();

    std::size_t pos = 0u;
    while (pos < cleaned_wikitext.size()) {
        if (cleaned_wikitext.substr(pos).starts_with("[[")) {
            const std::size_t close = findMatchingBrackets(cleaned_wikitext, pos);
            if (close != std::string_view::npos) {
                const std::string_view inner =
                    cleaned_wikitext.substr(pos + 2u, close - (pos + 2u));
                const std::string_view trimmed = trimAscii(inner);
                // Leading ':' like [[:Category:Foo]] is an inline link, NOT page category membership.
                if (!trimmed.empty() && trimmed.front() != ':' &&
                    startsWithCaseInsensitive(trimmed, "category:")) {
                    std::string_view cat_part = trimmed.substr(9u);
                    if (const std::size_t bar = cat_part.find('|'); bar != std::string_view::npos) {
                        cat_part = cat_part.substr(0u, bar);
                    }
                    std::string norm_cat = core::normalizeMediaWikiTitle(cat_part);
                    if (!norm_cat.empty() && !mapper.isMaintenanceCategory(norm_cat) &&
                        seen.insert(norm_cat).second) {
                        out_categories.push_back(std::move(norm_cat));
                    }
                    pos = close + 2u;
                    continue;
                }
                if (!trimmed.empty() && trimmed.front() != ':' &&
                    isMediaLinkTarget(trimmed)) {
                    pos = close + 2u;
                    continue;
                }
            }
        }
        body.push_back(cleaned_wikitext[pos]);
        ++pos;
    }

    return body;
}

[[nodiscard]] bool isKnownNonArticlePrefix(std::string_view prefix_raw, bool has_space_after_colon) {
    const std::string_view trimmed = trimAscii(prefix_raw);
    const std::string prefix = toAsciiLower(trimmed);
    if (prefix.empty()) {
        return false;
    }
    if (prefix.ends_with(" talk") || prefix.ends_with("_talk")) {
        return true;
    }

    constexpr std::array<std::string_view, 26> kCaseInsensitiveNamespaces = {
        "file", "image", "category", "special", "wikipedia", "wp", "project", "help",
        "template", "module", "media", "mediawiki", "portal", "user", "talk", "draft",
        "timedtext", "mos", "event", "book", "gadget", "topic",
        "simple", "commons", "wikidata", "wiktionary",
    };
    for (const std::string_view p : kCaseInsensitiveNamespaces) {
        if (prefix == p) {
            return true;
        }
    }

    // Interwiki language/sister codes are lowercase (or used without ": " title spacing),
    // preventing collisions with English article titles such as "It: Chapter Two".
    const bool starts_lower = !trimmed.empty() &&
        std::islower(static_cast<unsigned char>(trimmed.front())) != 0;
    if (!starts_lower && has_space_after_colon) {
        return false;
    }

    constexpr std::array<std::string_view, 45> kInterwikiPrefixes = {
        "en", "w", "wikt", "wikiquote", "wikibooks", "wikisource", "wikinews",
        "wikiversity", "wikivoyage", "meta", "m", "mw", "species", "incubator",
        "de", "fr", "es", "it", "pt", "ru", "ja", "zh", "ko", "ar", "nl", "pl",
        "sv", "no", "da", "fi", "uk", "cs", "hu", "ro", "tr", "he", "id", "vi",
        "th", "hi", "el", "bg", "ca", "la", "eo",
    };
    for (const std::string_view p : kInterwikiPrefixes) {
        if (prefix == p) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool isFooterHeadingTitle(std::string_view heading_plain) {
    const std::string lower = toAsciiLower(trimAscii(heading_plain));
    constexpr std::array<std::string_view, 9> kFooterTitles = {
        "references",
        "other websites",
        "related pages",
        "external links",
        "see also",
        "notes",
        "further reading",
        "sources",
        "bibliography",
    };
    for (const std::string_view f : kFooterTitles) {
        if (lower == f) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool isStrippedFooterOrMetaTemplate(std::string_view tname) noexcept {
    if (tname.empty()) {
        return true;
    }
    if (tname.contains("navbox") || tname.ends_with("stub") || tname == "stub" ||
        isDisambiguationTemplateName(tname)) {
        return true;
    }
    if (tname.starts_with("cite ") || tname == "cite" || tname.starts_with("citation") ||
        tname.starts_with("sfn") || tname.starts_with("harv") ||
        tname.starts_with("commonscat") || tname.starts_with("commons category") ||
        tname.starts_with("sister") || tname.starts_with("defaultsort") ||
        tname.starts_with("displaytitle") || tname.starts_with("shortdesc") ||
        tname.starts_with("short description") || tname.starts_with("use dmy") ||
        tname.starts_with("use mdy") || tname.starts_with("pp-") ||
        tname.starts_with("coord") || tname.starts_with("redirect")) {
        return true;
    }

    constexpr std::array<std::string_view, 24> kExactStripped = {
        "reflist", "references", "authority control", "commons", "cn", "fact", "who",
        "when", "clarify", "verify source", "good article", "very good article",
        "featured article", "toc", "notoc", "forcetoc", "monththisyear",
        "multiple issues", "unreferenced", "refimprove", "cleanup", "wikify",
        "portal", "portal bar",
    };
    for (const std::string_view exact : kExactStripped) {
        if (tname == exact) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool isBottomBoundaryTemplate(std::string_view tname) noexcept {
    return tname.contains("navbox") || tname == "authority control" ||
           tname == "reflist" || tname == "references";
}

struct ParsedTemplate {
    std::string name;
    std::vector<std::string_view> positional;
    std::vector<std::pair<std::string, std::string_view>> named;

    [[nodiscard]] std::string_view getNamed(std::string_view key) const noexcept {
        for (const auto& [k, v] : named) {
            if (k == key) {
                return v;
            }
        }
        return {};
    }
};

[[nodiscard]] ParsedTemplate parseTemplateArgs(std::string_view inner) {
    std::vector<std::string_view> parts;
    std::size_t brace_d = 0u;
    std::size_t bracket_d = 0u;
    std::size_t seg_start = 0u;

    for (std::size_t i = 0u; i < inner.size(); ++i) {
        if (i + 1u < inner.size()) {
            if (inner[i] == '{' && inner[i + 1u] == '{') {
                ++brace_d;
                ++i;
                continue;
            }
            if (inner[i] == '}' && inner[i + 1u] == '}') {
                if (brace_d > 0u) {
                    --brace_d;
                }
                ++i;
                continue;
            }
            if (inner[i] == '[' && inner[i + 1u] == '[') {
                ++bracket_d;
                ++i;
                continue;
            }
            if (inner[i] == ']' && inner[i + 1u] == ']') {
                if (bracket_d > 0u) {
                    --bracket_d;
                }
                ++i;
                continue;
            }
        }
        if (inner[i] == '|' && brace_d == 0u && bracket_d == 0u) {
            parts.push_back(inner.substr(seg_start, i - seg_start));
            seg_start = i + 1u;
        }
    }
    parts.push_back(inner.substr(seg_start));

    ParsedTemplate parsed;
    if (parts.empty()) {
        return parsed;
    }
    parsed.name = normalizeTemplateName(parts[0]);

    for (std::size_t i = 1u; i < parts.size(); ++i) {
        const std::string_view part = parts[i];
        std::size_t b_d = 0u;
        std::size_t k_d = 0u;
        std::size_t eq_pos = std::string_view::npos;
        for (std::size_t j = 0u; j < part.size(); ++j) {
            if (j + 1u < part.size()) {
                if (part[j] == '{' && part[j + 1u] == '{') {
                    ++b_d;
                    ++j;
                    continue;
                }
                if (part[j] == '}' && part[j + 1u] == '}') {
                    if (b_d > 0u) {
                        --b_d;
                    }
                    ++j;
                    continue;
                }
                if (part[j] == '[' && part[j + 1u] == '[') {
                    ++k_d;
                    ++j;
                    continue;
                }
                if (part[j] == ']' && part[j + 1u] == ']') {
                    if (k_d > 0u) {
                        --k_d;
                    }
                    ++j;
                    continue;
                }
            }
            if (part[j] == '=' && b_d == 0u && k_d == 0u) {
                eq_pos = j;
                break;
            }
        }

        if (eq_pos != std::string_view::npos) {
            const std::string_view key_sv = trimAscii(part.substr(0u, eq_pos));
            const std::string_view val_sv = trimAscii(part.substr(eq_pos + 1u));
            if (!key_sv.empty()) {
                parsed.named.emplace_back(toAsciiLower(key_sv), val_sv);
                continue;
            }
        }
        parsed.positional.push_back(trimAscii(part));
    }

    return parsed;
}

[[nodiscard]] bool isInfoboxNoiseKey(std::string_view key) noexcept {
    constexpr std::array<std::string_view, 26> kSkipKeys = {
        "image", "image_size", "imagesize", "image_caption", "alt", "caption",
        "logo", "logo_size", "logo_caption", "map", "map_caption", "map_size",
        "pushpin_map", "pushpin_label_position", "pushpin_map_caption",
        "coordinates", "module", "embed", "bodystyle", "title_style",
        "headerstyle", "labelstyle", "datastyle", "color", "background", "width",
    };
    for (const std::string_view sk : kSkipKeys) {
        if (key == sk) {
            return true;
        }
    }
    return key.starts_with("image") || key.starts_with("map_") ||
           key.starts_with("pushpin_") || key.ends_with("style");
}

[[nodiscard]] std::string formatInfoboxLabel(std::string_view key) {
    std::string out;
    out.reserve(key.size());
    for (const char c : key) {
        out.push_back(c == '_' ? ' ' : c);
    }
    if (!out.empty()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

enum class ArtifactTokenKind : std::uint8_t { None, Space, Sep, Dash, Wrapper };

struct ArtifactToken {
    ArtifactTokenKind kind = ArtifactTokenKind::None;
    std::size_t len = 0u;
};

[[nodiscard]] ArtifactToken matchArtifactTokenAt(std::string_view sv, std::size_t pos) noexcept {
    if (pos >= sv.size()) {
        return {};
    }
    const char c = sv[pos];
    if (isAsciiSpace(c)) {
        return {ArtifactTokenKind::Space, 1u};
    }
    if (c == ';' || c == ',' || c == '|' || c == '/' || c == ':') {
        return {ArtifactTokenKind::Sep, 1u};
    }
    if (c == '-') {
        return {ArtifactTokenKind::Dash, 1u};
    }
    if (c == '(' || c == ')' || c == '[' || c == ']') {
        return {ArtifactTokenKind::Wrapper, 1u};
    }
    const std::string_view tail = sv.substr(pos);
    if (tail.starts_with("\xC2\xA0")) {
        return {ArtifactTokenKind::Space, 2u};  // NBSP
    }
    if (tail.starts_with("\xC2\xB7")) {
        return {ArtifactTokenKind::Sep, 2u};  // middot
    }
    if (tail.starts_with("\xE2\x80\xA2")) {
        return {ArtifactTokenKind::Sep, 3u};  // bullet
    }
    if (tail.starts_with("\xE2\x80\x94") ||  // em-dash
        tail.starts_with("\xE2\x80\x93") ||  // en-dash
        tail.starts_with("\xE2\x88\x92")) {  // minus
        return {ArtifactTokenKind::Dash, 3u};
    }
    return {};
}

[[nodiscard]] ArtifactToken matchTrailingArtifactToken(
    std::string_view sv, std::size_t min_pos, std::size_t end_pos) noexcept {
    if (end_pos <= min_pos) {
        return {};
    }
    const char last = sv[end_pos - 1u];
    if (isAsciiSpace(last)) {
        return {ArtifactTokenKind::Space, 1u};
    }
    if (last == ';' || last == ',' || last == '|') {
        return {ArtifactTokenKind::Sep, 1u};
    }
    if (last == '-') {
        return {ArtifactTokenKind::Dash, 1u};
    }
    const std::size_t avail = end_pos - min_pos;
    if (avail >= 2u) {
        const std::string_view tail2 = sv.substr(end_pos - 2u, 2u);
        if (tail2 == "\xC2\xA0") {
            return {ArtifactTokenKind::Space, 2u};
        }
        if (tail2 == "\xC2\xB7") {
            return {ArtifactTokenKind::Sep, 2u};
        }
    }
    if (avail >= 3u) {
        const std::string_view tail3 = sv.substr(end_pos - 3u, 3u);
        if (tail3 == "\xE2\x80\xA2") {
            return {ArtifactTokenKind::Sep, 3u};
        }
        if (tail3 == "\xE2\x80\x94" || tail3 == "\xE2\x80\x93" || tail3 == "\xE2\x88\x92") {
            return {ArtifactTokenKind::Dash, 3u};
        }
    }
    return {};
}

[[nodiscard]] bool isEmptyWrapperContent(
    std::string_view inner, bool is_html, bool require_balanced_tags) noexcept {
    int tag_depth = 0;
    std::size_t pos = 0u;
    while (pos < inner.size()) {
        if (is_html && inner[pos] == '<') {
            const std::size_t gt = inner.find('>', pos + 1u);
            if (gt == std::string_view::npos) {
                return false;
            }
            const std::string_view tag = trimAscii(inner.substr(pos + 1u, gt - pos - 1u));
            if (require_balanced_tags) {
                const bool self_closing = !tag.empty() && tag.back() == '/';
                if (!self_closing) {
                    if (!tag.empty() && tag.front() == '/') {
                        --tag_depth;
                        if (tag_depth < 0) {
                            return false;
                        }
                    } else if (!startsWithCaseInsensitive(tag, "br") &&
                               !startsWithCaseInsensitive(tag, "hr")) {
                        ++tag_depth;
                    }
                }
            }
            pos = gt + 1u;
            continue;
        }
        if (is_html && inner[pos] == '&') {
            const std::string_view tail = inner.substr(pos);
            if (startsWithCaseInsensitive(tail, "&nbsp;")) {
                pos += 6u;
                continue;
            }
            if (startsWithCaseInsensitive(tail, "&ndash;") ||
                startsWithCaseInsensitive(tail, "&mdash;") ||
                startsWithCaseInsensitive(tail, "&minus;")) {
                pos += 7u;
                continue;
            }
        }
        const ArtifactToken tok = matchArtifactTokenAt(inner, pos);
        if (tok.kind == ArtifactTokenKind::None) {
            return false;
        }
        pos += tok.len;
    }
    return !require_balanced_tags || tag_depth == 0;
}

[[nodiscard]] bool isEffectivelyEmptyHtmlCell(std::string_view html) noexcept {
    return isEmptyWrapperContent(html, true, false);
}

[[nodiscard]] std::string cleanWrapperBody(std::string_view inner, bool is_html) {
    std::size_t start = 0u;
    while (start < inner.size()) {
        if (is_html && inner[start] == '<') {
            break;
        }
        const ArtifactToken tok = matchArtifactTokenAt(inner, start);
        if (tok.kind == ArtifactTokenKind::Space) {
            start += tok.len;
            continue;
        }
        if (tok.kind == ArtifactTokenKind::Sep) {
            // Preserve leading slash when directly preceding text (e.g. (/usr/bin)).
            if (inner[start] == '/') {
                const std::size_t after = start + tok.len;
                const ArtifactToken next_tok = matchArtifactTokenAt(inner, after);
                if (after < inner.size() && inner[after] != '<' &&
                    next_tok.kind != ArtifactTokenKind::Space &&
                    next_tok.kind != ArtifactTokenKind::Sep) {
                    break;
                }
            }
            // Preserve ':' at start unless followed by space/sep.
            if (inner[start] == ':') {
                const std::size_t after = start + tok.len;
                const ArtifactToken next_tok = matchArtifactTokenAt(inner, after);
                if (after < inner.size() && next_tok.kind != ArtifactTokenKind::Space &&
                    next_tok.kind != ArtifactTokenKind::Sep) {
                    break;
                }
            }
            start += tok.len;
            continue;
        }
        if (tok.kind == ArtifactTokenKind::Dash) {
            const std::size_t after = start + tok.len;
            const ArtifactToken next_tok = matchArtifactTokenAt(inner, after);
            if (after == inner.size() || (is_html && inner[after] == '<') ||
                next_tok.kind == ArtifactTokenKind::Space ||
                next_tok.kind == ArtifactTokenKind::Sep ||
                next_tok.kind == ArtifactTokenKind::Dash) {
                start += tok.len;
                continue;
            }
            break;
        }
        break;
    }

    std::size_t end = inner.size();
    while (end > start) {
        if (is_html && inner[end - 1u] == '>') {
            break;
        }
        const ArtifactToken tok = matchTrailingArtifactToken(inner, start, end);
        if (tok.kind == ArtifactTokenKind::Space || tok.kind == ArtifactTokenKind::Sep) {
            end -= tok.len;
            continue;
        }
        if (tok.kind == ArtifactTokenKind::Dash) {
            // Strip trailing dash only if preceded by space (preserves open ranges like (1990–)).
            const std::size_t before = end - tok.len;
            const ArtifactToken prev_tok = matchTrailingArtifactToken(inner, start, before);
            if (before == start || prev_tok.kind == ArtifactTokenKind::Space) {
                end = before;
                continue;
            }
            break;
        }
        break;
    }

    return std::string(inner.substr(start, end - start));
}

void stripEmptyInlineTagsOnce(std::string& s) {
    constexpr std::array<std::string_view, 8> kEmptyStripTags = {
        "b", "i", "u", "s", "small", "sup", "sub", "span",
    };
    std::string out;
    out.reserve(s.size());
    std::size_t pos = 0u;
    while (pos < s.size()) {
        if (s[pos] == '<') {
            const std::size_t gt = s.find('>', pos + 1u);
            if (gt != std::string_view::npos) {
                const std::string_view raw_tag = trimAscii(std::string_view(s).substr(pos + 1u, gt - pos - 1u));
                if (!raw_tag.empty() && raw_tag.front() != '/' && raw_tag.back() != '/') {
                    std::size_t name_end = 0u;
                    while (name_end < raw_tag.size() && !isAsciiSpace(raw_tag[name_end])) {
                        ++name_end;
                    }
                    const std::string tag_name = toAsciiLower(raw_tag.substr(0u, name_end));
                    bool is_target = false;
                    for (const std::string_view cand : kEmptyStripTags) {
                        if (tag_name == cand) {
                            is_target = true;
                            break;
                        }
                    }
                    if (is_target) {
                        std::size_t scan = gt + 1u;
                        bool saw_space = false;
                        while (scan < s.size() && isAsciiSpace(s[scan])) {
                            saw_space = true;
                            ++scan;
                        }
                        const std::string close_tag = std::format("</{}>", tag_name);
                        if (startsWithCaseInsensitive(std::string_view(s).substr(scan), close_tag)) {
                            const std::size_t after = scan + close_tag.size();
                            if (saw_space && !out.empty() && !isAsciiSpace(out.back()) &&
                                after < s.size() && !isAsciiSpace(s[after])) {
                                out.push_back(' ');
                            }
                            pos = after;
                            continue;
                        }
                    }
                }
                out.append(s, pos, gt + 1u - pos);
                pos = gt + 1u;
                continue;
            }
        }
        out.push_back(s[pos++]);
    }
    s.swap(out);
}

void cleanWrappersPass(std::string& s, bool is_html) {
    std::string out;
    out.reserve(s.size());
    std::vector<std::pair<std::size_t, char>> open_stack;
    bool in_code = false;

    for (std::size_t pos = 0u; pos < s.size(); ++pos) {
        if (is_html && s[pos] == '<') {
            const std::size_t gt = s.find('>', pos + 1u);
            if (gt != std::string_view::npos) {
                const std::string_view tag_body =
                    trimAscii(std::string_view(s).substr(pos + 1u, gt - pos - 1u));
                if (startsWithCaseInsensitive(tag_body, "code") &&
                    (tag_body.size() == 4u || isAsciiSpace(tag_body[4]))) {
                    in_code = true;
                    open_stack.clear();
                } else if (startsWithCaseInsensitive(tag_body, "/code")) {
                    in_code = false;
                    open_stack.clear();
                }
                out.append(s, pos, gt + 1u - pos);
                pos = gt;
                continue;
            }
        }

        const char ch = s[pos];
        if (!in_code && (ch == '(' || ch == '[')) {
            open_stack.emplace_back(out.size(), ch);
            out.push_back(ch);
            continue;
        }

        if (!in_code && (ch == ')' || ch == ']')) {
            const char expected_open = (ch == ')') ? '(' : '[';
            if (!open_stack.empty() && open_stack.back().second == expected_open) {
                const std::size_t open_pos = open_stack.back().first;
                open_stack.pop_back();
                const std::string_view inner = std::string_view(out).substr(open_pos + 1u);

                if (isEmptyWrapperContent(inner, is_html, true)) {
                    const bool preserve_call =
                        inner.empty() && open_pos > 0u &&
                        (std::isalnum(static_cast<unsigned char>(out[open_pos - 1u])) != 0 ||
                         out[open_pos - 1u] == '_');
                    if (preserve_call) {
                        out.push_back(ch);
                        continue;
                    }
                    out.resize(open_pos);
                    const bool next_is_end = (pos + 1u == s.size());
                    const char next_ch = next_is_end ? '\0' : s[pos + 1u];
                    const bool next_is_space = !next_is_end && isAsciiSpace(next_ch);
                    const bool next_is_punct =
                        !next_is_end && (next_ch == '.' || next_ch == ',' || next_ch == ';' ||
                                         next_ch == ':' || next_ch == '!' || next_ch == '?' ||
                                         next_ch == ')' || next_ch == ']');
                    if (!out.empty() && isAsciiSpace(out.back()) &&
                        (next_is_end || next_is_space || next_is_punct)) {
                        out.pop_back();
                    } else if ((out.empty() || isAsciiSpace(out.back()) ||
                                out.back() == '(' || out.back() == '[') &&
                               next_is_space) {
                        ++pos;
                    }
                    continue;
                }

                std::string cleaned_inner = cleanWrapperBody(inner, is_html);
                if (cleaned_inner.empty()) {
                    out.resize(open_pos);
                    const bool next_is_end = (pos + 1u == s.size());
                    const char next_ch = next_is_end ? '\0' : s[pos + 1u];
                    if (!out.empty() && isAsciiSpace(out.back()) &&
                        (next_is_end || isAsciiSpace(next_ch))) {
                        out.pop_back();
                    }
                    continue;
                }
                out.resize(open_pos + 1u);
                out.append(cleaned_inner);
                out.push_back(ch);
                continue;
            }
            open_stack.clear();
        }

        out.push_back(ch);
    }

    s.swap(out);
}

void collapsePunctuationPass(std::string& s, bool is_html) {
    std::string out;
    out.reserve(s.size());
    bool in_code = false;

    for (std::size_t pos = 0u; pos < s.size(); ++pos) {
        if (is_html && s[pos] == '<') {
            const std::size_t gt = s.find('>', pos + 1u);
            if (gt != std::string_view::npos) {
                const std::string_view tag_body =
                    trimAscii(std::string_view(s).substr(pos + 1u, gt - pos - 1u));
                if (startsWithCaseInsensitive(tag_body, "code") &&
                    (tag_body.size() == 4u || isAsciiSpace(tag_body[4]))) {
                    in_code = true;
                } else if (startsWithCaseInsensitive(tag_body, "/code")) {
                    in_code = false;
                }
                out.append(s, pos, gt + 1u - pos);
                pos = gt;
                continue;
            }
        }

        const char ch = s[pos];
        if (!in_code) {
            if (isAsciiSpace(ch)) {
                if (out.empty() || isAsciiSpace(out.back()) ||
                    out.back() == '(' || out.back() == '[') {
                    continue;
                }
                out.push_back(' ');
                continue;
            }
            if (ch == ',' || ch == ';') {
                while (!out.empty() && isAsciiSpace(out.back())) {
                    out.pop_back();
                }
                if (!out.empty() && (out.back() == ',' || out.back() == ';')) {
                    if (ch == ',' && out.back() == ';') {
                        continue;
                    }
                    if (ch == ';' && out.back() == ',') {
                        continue;
                    }
                    continue;
                }
                if (!out.empty() && (out.back() == '(' || out.back() == '[')) {
                    continue;
                }
                out.push_back(ch);
                continue;
            }
            if (ch == '.') {
                const bool next_boundary =
                    (pos + 1u == s.size()) || isAsciiSpace(s[pos + 1u]) ||
                    s[pos + 1u] == '<' || s[pos + 1u] == ')' || s[pos + 1u] == ']';
                if (next_boundary) {
                    while (!out.empty() && isAsciiSpace(out.back())) {
                        out.pop_back();
                    }
                }
                out.push_back(ch);
                continue;
            }
        }

        out.push_back(ch);
    }

    while (!out.empty() && isAsciiSpace(out.back())) {
        out.pop_back();
    }
    s.swap(out);
}

void cleanRenderedArtifacts(std::string& s, bool is_html) {
    for (int pass = 0; pass < 4; ++pass) {
        const std::string before = s;
        if (is_html) {
            stripEmptyInlineTagsOnce(s);
        }
        cleanWrappersPass(s, is_html);
        collapsePunctuationPass(s, is_html);
        if (s == before) {
            break;
        }
    }
}

void trimInfoboxCellEdges(std::string& cell_html) {
    while (!cell_html.empty()) {
        const std::string before = cell_html;
        const std::string_view trimmed = trimAscii(cell_html);
        if (trimmed.size() != cell_html.size()) {
            cell_html.assign(trimmed);
        }
        if (startsWithCaseInsensitive(cell_html, "<br/>")) {
            cell_html.erase(0u, 5u);
            continue;
        }
        if (startsWithCaseInsensitive(cell_html, "<br>")) {
            cell_html.erase(0u, 4u);
            continue;
        }
        if (!cell_html.empty() && (cell_html.front() == ';' || cell_html.front() == ',')) {
            cell_html.erase(0u, 1u);
            continue;
        }
        if (cell_html.size() >= 5u &&
            startsWithCaseInsensitive(std::string_view(cell_html).substr(cell_html.size() - 5u), "<br/>")) {
            cell_html.erase(cell_html.size() - 5u);
            continue;
        }
        if (cell_html.size() >= 4u &&
            startsWithCaseInsensitive(std::string_view(cell_html).substr(cell_html.size() - 4u), "<br>")) {
            cell_html.erase(cell_html.size() - 4u);
            continue;
        }
        if (!cell_html.empty() && (cell_html.back() == ';' || cell_html.back() == ',')) {
            cell_html.pop_back();
            continue;
        }
        if (cell_html == before) {
            break;
        }
    }
}

struct TocEntry {
    int level = 2;
    std::string id;
    std::string title;
};

struct ConvertContext {
    std::string_view article_title;
    const RedirectResolver& resolver;
    std::string html;
    std::string plain;
    std::vector<TocEntry> toc;
    std::unordered_set<std::string> used_anchors;
    std::unordered_set<core::DocId> seen_targets;
    std::vector<core::DocId> resolved_targets;
    bool had_raw_links = false;
    bool stop_links = false;

    void recordTarget(core::DocId id) {
        if (stop_links || id == core::kInvalidDocId) {
            return;
        }
        had_raw_links = true;
        if (seen_targets.insert(id).second) {
            resolved_targets.push_back(id);
        }
    }
};

void renderInlineWikitext(
    std::string_view text,
    ConvertContext& ctx,
    std::string& out_html,
    std::string& out_plain,
    int recursion_depth = 0);

void resolveAndRenderWikiLink(
    std::string_view target_raw,
    std::string_view label_raw,
    bool has_pipe,
    ConvertContext& ctx,
    std::string& out_html,
    std::string& out_plain) {
    target_raw = trimAscii(target_raw);
    if (target_raw.empty()) {
        return;
    }

    if (isMediaLinkTarget(target_raw)) {
        return;
    }

    bool leading_colon = false;
    if (target_raw.front() == ':') {
        leading_colon = true;
        target_raw = trimAscii(target_raw.substr(1u));
        if (target_raw.empty()) {
            return;
        }
    }

    // Intra-page section anchor [[#Section|Label]]
    if (target_raw.front() == '#') {
        const std::string_view display =
            (has_pipe && !trimAscii(label_raw).empty()) ? trimAscii(label_raw) : target_raw.substr(1u);
        appendHtmlEscaped(out_html, display);
        appendPlainTextWord(out_plain, display);
        return;
    }

    std::string_view display = trimAscii(label_raw);
    if (!has_pipe) {
        display = target_raw;
    } else if (display.empty()) {
        // MediaWiki pipe trick: [[Foo (bar)|]] -> "Foo"
        display = target_raw;
        if (const std::size_t paren = display.find(" ("); paren != std::string_view::npos) {
            display = display.substr(0u, paren);
        } else if (const std::size_t comma = display.find(", "); comma != std::string_view::npos) {
            display = display.substr(0u, comma);
        }
    }

    bool is_non_article = leading_colon;
    if (!is_non_article) {
        if (const std::size_t colon = target_raw.find(':'); colon != std::string_view::npos) {
            const bool space_after =
                (colon + 1u < target_raw.size() && isAsciiSpace(target_raw[colon + 1u]));
            if (isKnownNonArticlePrefix(target_raw.substr(0u, colon), space_after)) {
                is_non_article = true;
            }
        }
    }

    if (is_non_article) {
        if (startsWithCaseInsensitive(display, "category:")) {
            display = trimAscii(display.substr(9u));
        }
        appendHtmlEscaped(out_html, display);
        appendPlainTextWord(out_plain, display);
        return;
    }

    const std::string norm_target = core::normalizeMediaWikiTitle(target_raw);
    if (norm_target.empty()) {
        appendHtmlEscaped(out_html, display);
        appendPlainTextWord(out_plain, display);
        return;
    }

    core::DocId target_id = core::kInvalidDocId;
    if (!ctx.stop_links && ctx.resolver.resolve_target) {
        target_id = ctx.resolver.resolve_target(norm_target);
    }

    if (target_id != core::kInvalidDocId) {
        ctx.recordTarget(target_id);
        out_html.append(std::format("<a href=\"doc://{}\">", target_id));
        appendHtmlEscaped(out_html, display);
        out_html.append("</a>");
    } else {
        out_html.append("<span class=\"redlink\">");
        appendHtmlEscaped(out_html, display);
        out_html.append("</span>");
    }
    appendPlainTextWord(out_plain, display);
}

void renderInfoboxTemplate(
    const ParsedTemplate& tmpl,
    ConvertContext& ctx,
    std::string& out_html,
    std::string& out_plain,
    int recursion_depth) {
    std::string_view title_val = tmpl.getNamed("name");
    if (title_val.empty()) {
        title_val = tmpl.getNamed("title");
    }
    if (title_val.empty()) {
        title_val = tmpl.getNamed("official_name");
    }
    if (title_val.empty()) {
        title_val = tmpl.getNamed("common_name");
    }
    if (title_val.empty()) {
        title_val = ctx.article_title;
    }

    std::string rows_html;
    std::string rows_plain;
    for (const auto& [key, val] : tmpl.named) {
        if (val.empty() || isInfoboxNoiseKey(key) ||
            key == "name" || key == "title" || key == "official_name" || key == "common_name") {
            continue;
        }
        std::string cell_html;
        std::string cell_plain;
        renderInlineWikitext(val, ctx, cell_html, cell_plain, recursion_depth + 1);
        cleanRenderedArtifacts(cell_html, true);
        trimInfoboxCellEdges(cell_html);
        cleanRenderedArtifacts(cell_plain, false);
        const std::string_view cell_plain_trimmed = trimAscii(cell_plain);
        if (cell_html.empty() || isEffectivelyEmptyHtmlCell(cell_html) || cell_plain_trimmed.empty()) {
            continue;
        }
        const std::string label = formatInfoboxLabel(key);
        rows_html.append("<tr><th>");
        appendHtmlEscaped(rows_html, label);
        rows_html.append("</th><td>");
        rows_html.append(cell_html);
        rows_html.append("</td></tr>");

        appendPlainTextWord(rows_plain, label);
        appendPlainTextWord(rows_plain, " ");
        appendPlainTextWord(rows_plain, cell_plain_trimmed);
        ensurePlainNewline(rows_plain);
    }

    if (rows_html.empty()) {
        return;
    }

    out_html.append("<table class=\"infobox\">");
    if (!title_val.empty()) {
        std::string hdr_html;
        std::string hdr_plain;
        renderInlineWikitext(title_val, ctx, hdr_html, hdr_plain, recursion_depth + 1);
        cleanRenderedArtifacts(hdr_html, true);
        trimInfoboxCellEdges(hdr_html);
        if (!hdr_html.empty() && !isEffectivelyEmptyHtmlCell(hdr_html)) {
            out_html.append("<tr class=\"infobox-header\"><th colspan=\"2\">");
            out_html.append(hdr_html);
            out_html.append("</th></tr>");
        }
    }
    out_html.append(rows_html);
    out_html.append("</table>");
    out_plain.append(rows_plain);
}

void renderTemplate(
    std::string_view inner,
    ConvertContext& ctx,
    std::string& out_html,
    std::string& out_plain,
    bool block_context,
    int recursion_depth) {
    if (recursion_depth > 8) {
        return;
    }
    const ParsedTemplate tmpl = parseTemplateArgs(inner);
    if (tmpl.name.empty()) {
        return;
    }

    if (isStrippedFooterOrMetaTemplate(tmpl.name)) {
        if (isBottomBoundaryTemplate(tmpl.name)) {
            ctx.stop_links = true;
        }
        return;
    }

    if (tmpl.name == "infobox" || tmpl.name.starts_with("infobox ") ||
        tmpl.name == "taxobox" || tmpl.name == "speciesbox") {
        renderInfoboxTemplate(tmpl, ctx, out_html, out_plain, recursion_depth);
        return;
    }

    if (tmpl.name == "nowrap" || tmpl.name == "nobr") {
        if (!tmpl.positional.empty()) {
            renderInlineWikitext(tmpl.positional[0], ctx, out_html, out_plain, recursion_depth + 1);
        }
        return;
    }

    if (tmpl.name == "small") {
        if (!tmpl.positional.empty()) {
            out_html.append("<small>");
            renderInlineWikitext(tmpl.positional[0], ctx, out_html, out_plain, recursion_depth + 1);
            out_html.append("</small>");
        }
        return;
    }

    if (tmpl.name == "lang" || tmpl.name.starts_with("lang-")) {
        std::string_view text_arg;
        if (tmpl.name == "lang") {
            text_arg = (tmpl.positional.size() >= 2u) ? tmpl.positional[1]
                     : (!tmpl.positional.empty() ? tmpl.positional[0] : std::string_view{});
        } else {
            text_arg = tmpl.getNamed("text");
            if (text_arg.empty() && !tmpl.positional.empty()) {
                text_arg = tmpl.positional[0];
            }
        }
        if (!text_arg.empty()) {
            renderInlineWikitext(text_arg, ctx, out_html, out_plain, recursion_depth + 1);
        }
        return;
    }

    if (tmpl.name == "convert") {
        if (!tmpl.positional.empty()) {
            std::string formatted;
            formatted.append(tmpl.positional[0]);
            if (tmpl.positional.size() >= 3u &&
                (tmpl.positional[1] == "-" || tmpl.positional[1] == "to")) {
                formatted.append("–");
                formatted.append(tmpl.positional[2]);
                if (tmpl.positional.size() >= 4u && !tmpl.positional[3].empty()) {
                    formatted.push_back(' ');
                    formatted.append(tmpl.positional[3]);
                }
            } else if (tmpl.positional.size() >= 2u && !tmpl.positional[1].empty()) {
                formatted.push_back(' ');
                formatted.append(tmpl.positional[1]);
            }
            appendHtmlEscaped(out_html, formatted);
            appendPlainTextWord(out_plain, formatted);
        }
        return;
    }

    if (tmpl.name == "flag" || tmpl.name == "flagcountry" || tmpl.name == "flagu") {
        if (!tmpl.positional.empty() && !tmpl.positional[0].empty()) {
            const std::string_view target = tmpl.positional[0];
            const std::string_view label =
                (tmpl.positional.size() >= 2u && !tmpl.positional[1].empty())
                    ? tmpl.positional[1]
                    : target;
            resolveAndRenderWikiLink(target, label, true, ctx, out_html, out_plain);
        }
        return;
    }

    if (tmpl.name == "flagicon") {
        if (!tmpl.positional.empty() && !tmpl.positional[0].empty()) {
            out_html.append("<span class=\"flag\">[");
            appendHtmlEscaped(out_html, tmpl.positional[0]);
            out_html.append("]</span>");
            appendPlainTextWord(out_plain, tmpl.positional[0]);
        }
        return;
    }

    if (tmpl.name == "main" || tmpl.name == "further" || tmpl.name == "see also") {
        if (!tmpl.positional.empty()) {
            const std::string_view prefix_label =
                (tmpl.name == "main") ? "Main article: " : "See also: ";
            if (block_context) {
                out_html.append("<p class=\"hatnote\"><i>");
            } else {
                out_html.append("<span class=\"hatnote\"><i>");
            }
            out_html.append(prefix_label);
            appendPlainTextWord(out_plain, prefix_label);
            bool first = true;
            for (const std::string_view arg : tmpl.positional) {
                if (arg.empty()) {
                    continue;
                }
                if (!first) {
                    out_html.append(", ");
                    appendPlainTextWord(out_plain, ", ");
                }
                first = false;
                resolveAndRenderWikiLink(arg, arg, false, ctx, out_html, out_plain);
            }
            out_html.append(block_context ? "</i></p>" : "</i></span>");
        }
        return;
    }

    if (tmpl.name == "sortname") {
        if (tmpl.positional.size() >= 2u) {
            const std::string display =
                std::format("{} {}", tmpl.positional[0], tmpl.positional[1]);
            if (tmpl.getNamed("nolink") == "1") {
                appendHtmlEscaped(out_html, display);
                appendPlainTextWord(out_plain, display);
            } else {
                const std::string_view target =
                    (tmpl.positional.size() >= 3u && !tmpl.positional[2].empty())
                        ? tmpl.positional[2]
                        : std::string_view(display);
                resolveAndRenderWikiLink(target, display, true, ctx, out_html, out_plain);
            }
        }
        return;
    }

    if (tmpl.name == "quote" || tmpl.name == "blockquote" || tmpl.name == "cquote") {
        std::string_view quote_txt = tmpl.getNamed("text");
        if (quote_txt.empty() && !tmpl.positional.empty()) {
            quote_txt = tmpl.positional[0];
        }
        if (!quote_txt.empty()) {
            out_html.append("<blockquote>");
            renderInlineWikitext(quote_txt, ctx, out_html, out_plain, recursion_depth + 1);
            out_html.append("</blockquote>");
        }
        return;
    }

    if (tmpl.name == "as of") {
        if (!tmpl.positional.empty()) {
            std::string phrase = std::format("As of {}", tmpl.positional[0]);
            if (tmpl.positional.size() >= 2u && !tmpl.positional[1].empty()) {
                phrase.push_back(' ');
                phrase.append(tmpl.positional[1]);
            }
            appendHtmlEscaped(out_html, phrase);
            appendPlainTextWord(out_plain, phrase);
        }
        return;
    }

    if (tmpl.name.starts_with("birth date") || tmpl.name.starts_with("death date")) {
        if (!tmpl.positional.empty() && !tmpl.positional[0].empty()) {
            std::string date_str(tmpl.positional[0]);
            if (tmpl.positional.size() >= 2u && !tmpl.positional[1].empty()) {
                date_str.push_back('-');
                if (tmpl.positional[1].size() == 1u) {
                    date_str.push_back('0');
                }
                date_str.append(tmpl.positional[1]);
                if (tmpl.positional.size() >= 3u && !tmpl.positional[2].empty()) {
                    date_str.push_back('-');
                    if (tmpl.positional[2].size() == 1u) {
                        date_str.push_back('0');
                    }
                    date_str.append(tmpl.positional[2]);
                }
            }
            appendHtmlEscaped(out_html, date_str);
            appendPlainTextWord(out_plain, date_str);
        }
        return;
    }

    if (tmpl.name == "nihongo" && !tmpl.positional.empty()) {
        renderInlineWikitext(tmpl.positional[0], ctx, out_html, out_plain, recursion_depth + 1);
        return;
    }

    if (tmpl.name == "ipa" || tmpl.name == "url") {
        if (!tmpl.positional.empty()) {
            const std::string_view val =
                (tmpl.name == "url" && tmpl.positional.size() >= 2u && !tmpl.positional[1].empty())
                    ? tmpl.positional[1]
                    : tmpl.positional[0];
            appendHtmlEscaped(out_html, val);
            appendPlainTextWord(out_plain, val);
        }
        return;
    }
}

void renderInlineWikitext(
    std::string_view text,
    ConvertContext& ctx,
    std::string& out_html,
    std::string& out_plain,
    int recursion_depth) {
    if (recursion_depth > 10) {
        return;
    }

    bool bold_open = false;
    bool italic_open = false;
    std::size_t pos = 0u;

    auto closeFormatting = [&]() {
        if (italic_open) {
            out_html.append("</i>");
            italic_open = false;
        }
        if (bold_open) {
            out_html.append("</b>");
            bold_open = false;
        }
    };

    while (pos < text.size()) {
        // Template {{ ... }}
        if (pos + 1u < text.size() && text[pos] == '{' && text[pos + 1u] == '{') {
            if (pos + 2u < text.size() && text[pos + 2u] == '{') {
                // Skip raw template parameter {{{param}}}
                const std::size_t close_triple = text.find("}}}", pos + 3u);
                pos = (close_triple == std::string_view::npos) ? text.size() : (close_triple + 3u);
                continue;
            }
            const std::size_t close = findMatchingBraces(text, pos);
            if (close != std::string_view::npos) {
                renderTemplate(
                    text.substr(pos + 2u, close - (pos + 2u)),
                    ctx,
                    out_html,
                    out_plain,
                    false,
                    recursion_depth + 1);
                pos = close + 2u;
                continue;
            }
        }

        // Wikilink [[ ... ]]
        if (pos + 1u < text.size() && text[pos] == '[' && text[pos + 1u] == '[') {
            const std::size_t close = findMatchingBrackets(text, pos);
            if (close != std::string_view::npos) {
                const std::string_view inner = text.substr(pos + 2u, close - (pos + 2u));
                // Split on first '|' outside nested brackets.
                std::size_t bar_pos = std::string_view::npos;
                std::size_t nested = 0u;
                for (std::size_t k = 0u; k < inner.size(); ++k) {
                    if (k + 1u < inner.size() && inner[k] == '[' && inner[k + 1u] == '[') {
                        ++nested;
                        ++k;
                    } else if (k + 1u < inner.size() && inner[k] == ']' && inner[k + 1u] == ']') {
                        if (nested > 0u) {
                            --nested;
                        }
                        ++k;
                    } else if (inner[k] == '|' && nested == 0u) {
                        bar_pos = k;
                        break;
                    }
                }
                if (bar_pos == std::string_view::npos) {
                    resolveAndRenderWikiLink(inner, inner, false, ctx, out_html, out_plain);
                } else {
                    resolveAndRenderWikiLink(
                        inner.substr(0u, bar_pos),
                        inner.substr(bar_pos + 1u),
                        true,
                        ctx,
                        out_html,
                        out_plain);
                }
                pos = close + 2u;
                continue;
            }
        }

        // External link [http://... label] or [https://... label]
        if (text[pos] == '[' && (pos + 1u >= text.size() || text[pos + 1u] != '[')) {
            if (startsWithCaseInsensitive(text.substr(pos + 1u), "http://") ||
                startsWithCaseInsensitive(text.substr(pos + 1u), "https://")) {
                const std::size_t close = text.find(']', pos + 1u);
                if (close != std::string_view::npos) {
                    const std::string_view inside =
                        trimAscii(text.substr(pos + 1u, close - (pos + 1u)));
                    if (const std::size_t sp = inside.find(' '); sp != std::string_view::npos) {
                        const std::string_view label = trimAscii(inside.substr(sp + 1u));
                        out_html.append("<span class=\"extlink\">");
                        appendHtmlEscaped(out_html, label);
                        out_html.append("</span>");
                        appendPlainTextWord(out_plain, label);
                    }
                    pos = close + 1u;
                    continue;
                }
            }
        }

        // Bold/Italic quotes: ''''', ''', ''
        if (text[pos] == '\'') {
            std::size_t qcount = 0u;
            while (pos + qcount < text.size() && text[pos + qcount] == '\'') {
                ++qcount;
            }
            if (qcount >= 5u) {
                if (bold_open) {
                    out_html.append("</b>");
                    bold_open = false;
                } else {
                    out_html.append("<b>");
                    bold_open = true;
                }
                if (italic_open) {
                    out_html.append("</i>");
                    italic_open = false;
                } else {
                    out_html.append("<i>");
                    italic_open = true;
                }
                pos += 5u;
                continue;
            }
            if (qcount >= 3u) {
                if (bold_open) {
                    out_html.append("</b>");
                    bold_open = false;
                } else {
                    out_html.append("<b>");
                    bold_open = true;
                }
                pos += 3u;
                continue;
            }
            if (qcount == 2u) {
                if (italic_open) {
                    out_html.append("</i>");
                    italic_open = false;
                } else {
                    out_html.append("<i>");
                    italic_open = true;
                }
                pos += 2u;
                continue;
            }
        }

        // Safe inline HTML tags & <nowiki>
        if (text[pos] == '<') {
            const std::size_t gt = text.find('>', pos + 1u);
            if (gt != std::string_view::npos) {
                const std::string_view tag = trimAscii(text.substr(pos + 1u, gt - (pos + 1u)));
                const std::string lower_tag = toAsciiLower(tag);
                if (lower_tag == "br" || lower_tag == "br/" || lower_tag == "br /") {
                    out_html.append("<br/>");
                    appendPlainTextWord(out_plain, " ");
                    pos = gt + 1u;
                    continue;
                }
                if (lower_tag == "nowiki") {
                    const std::size_t close_nw = findCaseInsensitive(text, "</nowiki>", gt + 1u);
                    if (close_nw != std::string_view::npos) {
                        const std::string_view nw = text.substr(gt + 1u, close_nw - (gt + 1u));
                        appendHtmlEscaped(out_html, nw);
                        appendPlainTextWord(out_plain, nw);
                        pos = close_nw + 9u;
                        continue;
                    }
                }
                constexpr std::array<std::string_view, 12> kSafeInline = {
                    "sup", "/sup", "sub", "/sub", "code", "/code",
                    "small", "/small", "s", "/s", "u", "/u",
                };
                bool is_safe = false;
                for (const std::string_view s_tag : kSafeInline) {
                    if (lower_tag == s_tag) {
                        is_safe = true;
                        break;
                    }
                }
                if (is_safe) {
                    out_html.push_back('<');
                    out_html.append(lower_tag);
                    out_html.push_back('>');
                    pos = gt + 1u;
                    continue;
                }
            }
        }

        // Common HTML typographic entities
        if (text[pos] == '&') {
            struct EntityMap {
                std::string_view ent;
                std::string_view utf8;
            };
            constexpr std::array<EntityMap, 8> kEntities = {{
                {"&nbsp;", " "},
                {"&ndash;", "–"},
                {"&mdash;", "—"},
                {"&hellip;", "…"},
                {"&times;", "×"},
                {"&minus;", "−"},
                {"&deg;", "°"},
                {"&amp;", "&"},
            }};
            bool matched = false;
            for (const auto& em : kEntities) {
                if (startsWithCaseInsensitive(text.substr(pos), em.ent)) {
                    appendHtmlEscaped(out_html, em.utf8);
                    appendPlainTextWord(out_plain, em.utf8);
                    pos += em.ent.size();
                    matched = true;
                    break;
                }
            }
            if (matched) {
                continue;
            }
        }

        // Plain character
        const char ch = text[pos++];
        if (ch == '&') {
            out_html.append("&amp;");
            out_plain.push_back('&');
        } else if (ch == '<') {
            out_html.append("&lt;");
            out_plain.push_back('<');
        } else if (ch == '>') {
            out_html.append("&gt;");
            out_plain.push_back('>');
        } else if (ch == '"') {
            out_html.append("&quot;");
            out_plain.push_back('"');
        } else {
            out_html.push_back(ch);
            appendPlainTextWord(out_plain, std::string_view(&ch, 1u));
        }
    }

    closeFormatting();
}

[[nodiscard]] std::vector<std::string_view> splitTopLevelTableCells(
    std::string_view row, std::string_view delim) {
    std::vector<std::string_view> cells;
    std::size_t brace_d = 0u;
    std::size_t bracket_d = 0u;
    std::size_t start = 0u;

    for (std::size_t i = 0u; i < row.size(); ++i) {
        if (i + 1u < row.size()) {
            if (row[i] == '{' && row[i + 1u] == '{') {
                ++brace_d;
                ++i;
                continue;
            }
            if (row[i] == '}' && row[i + 1u] == '}') {
                if (brace_d > 0u) {
                    --brace_d;
                }
                ++i;
                continue;
            }
            if (row[i] == '[' && row[i + 1u] == '[') {
                ++bracket_d;
                ++i;
                continue;
            }
            if (row[i] == ']' && row[i + 1u] == ']') {
                if (bracket_d > 0u) {
                    --bracket_d;
                }
                ++i;
                continue;
            }
        }
        if (brace_d == 0u && bracket_d == 0u &&
            row.substr(i).starts_with(delim)) {
            cells.push_back(row.substr(start, i - start));
            i += delim.size() - 1u;
            start = i + 1u;
        }
    }
    cells.push_back(row.substr(start));
    return cells;
}

[[nodiscard]] std::string_view stripTableCellAttributes(std::string_view cell) noexcept {
    std::size_t brace_d = 0u;
    std::size_t bracket_d = 0u;
    for (std::size_t i = 0u; i < cell.size(); ++i) {
        if (i + 1u < cell.size()) {
            if (cell[i] == '{' && cell[i + 1u] == '{') {
                ++brace_d;
                ++i;
                continue;
            }
            if (cell[i] == '}' && cell[i + 1u] == '}') {
                if (brace_d > 0u) {
                    --brace_d;
                }
                ++i;
                continue;
            }
            if (cell[i] == '[' && cell[i + 1u] == '[') {
                ++bracket_d;
                ++i;
                continue;
            }
            if (cell[i] == ']' && cell[i + 1u] == ']') {
                if (bracket_d > 0u) {
                    --bracket_d;
                }
                ++i;
                continue;
            }
        }
        if (cell[i] == '|' && brace_d == 0u && bracket_d == 0u) {
            return trimAscii(cell.substr(i + 1u));
        }
    }
    return trimAscii(cell);
}

void renderWikiTable(
    const std::vector<std::string_view>& lines,
    std::size_t& line_idx,
    ConvertContext& ctx) {
    ++line_idx;  // skip opening "{| ..."

    struct TableRow {
        bool is_header = false;
        std::vector<std::pair<bool, std::string_view>> cells;  // {is_th, raw_text}
    };
    std::vector<TableRow> rows;
    TableRow current_row;
    std::size_t nested_depth = 1u;

    while (line_idx < lines.size() && nested_depth > 0u) {
        const std::string_view line = trimAscii(lines[line_idx]);
        ++line_idx;

        if (line.starts_with("{|")) {
            ++nested_depth;
            continue;
        }
        if (line.starts_with("|}")) {
            --nested_depth;
            if (nested_depth == 0u) {
                break;
            }
            continue;
        }
        if (nested_depth > 1u) {
            continue;
        }
        if (line.starts_with("|-")) {
            if (!current_row.cells.empty()) {
                rows.push_back(std::move(current_row));
                current_row = TableRow{};
            }
            continue;
        }
        if (line.starts_with("|+")) {
            continue;  // table caption
        }
        if (line.starts_with("!")) {
            const std::vector<std::string_view> parts =
                splitTopLevelTableCells(line.substr(1u), "!!");
            for (const std::string_view p : parts) {
                current_row.cells.emplace_back(true, stripTableCellAttributes(p));
            }
            continue;
        }
        if (line.starts_with("|")) {
            const std::vector<std::string_view> parts =
                splitTopLevelTableCells(line.substr(1u), "||");
            for (const std::string_view p : parts) {
                current_row.cells.emplace_back(false, stripTableCellAttributes(p));
            }
            continue;
        }
    }
    if (!current_row.cells.empty()) {
        rows.push_back(std::move(current_row));
    }

    if (rows.empty()) {
        return;
    }

    ctx.html.append("<table class=\"wikitable\">");
    for (const TableRow& r : rows) {
        ctx.html.append("<tr>");
        for (const auto& [is_th, cell_txt] : r.cells) {
            std::string cell_html;
            std::string cell_plain;
            renderInlineWikitext(cell_txt, ctx, cell_html, cell_plain);
            cleanRenderedArtifacts(cell_html, true);
            cleanRenderedArtifacts(cell_plain, false);
            ctx.html.append(is_th ? "<th>" : "<td>");
            ctx.html.append(cell_html);
            ctx.html.append(is_th ? "</th>" : "</td>");
            appendPlainTextWord(ctx.plain, trimAscii(cell_plain));
            appendPlainTextWord(ctx.plain, " ");
        }
        ctx.html.append("</tr>");
        ensurePlainNewline(ctx.plain);
    }
    ctx.html.append("</table>");
}

struct HeadingMatch {
    int level = 0;
    std::string_view content;
};

[[nodiscard]] HeadingMatch parseHeadingLine(std::string_view line) noexcept {
    line = trimAscii(line);
    if (line.size() < 4u || line.front() != '=' || line.back() != '=') {
        return {};
    }
    std::size_t left = 0u;
    while (left < line.size() && line[left] == '=') {
        ++left;
    }
    std::size_t right = 0u;
    while (right < line.size() && line[line.size() - 1u - right] == '=') {
        ++right;
    }
    if (left < 2u || right < 2u || left + right >= line.size()) {
        return {};
    }
    const std::size_t raw_lvl = std::min(left, right);
    const int clamped_lvl = static_cast<int>(std::clamp<std::size_t>(raw_lvl, 2u, 4u));
    return HeadingMatch{
        clamped_lvl,
        trimAscii(line.substr(raw_lvl, line.size() - 2u * raw_lvl)),
    };
}

}  // namespace

std::string extractRedirectFromWikitext(std::string_view wikitext) {
    // Strip optional UTF-8 BOM
    if (wikitext.size() >= 3u &&
        static_cast<unsigned char>(wikitext[0]) == 0xEFu &&
        static_cast<unsigned char>(wikitext[1]) == 0xBBu &&
        static_cast<unsigned char>(wikitext[2]) == 0xBFu) {
        wikitext.remove_prefix(3u);
    }

    std::size_t pos = 0u;
    while (pos < wikitext.size()) {
        while (pos < wikitext.size() && isAsciiSpace(wikitext[pos])) {
            ++pos;
        }
        if (pos < wikitext.size() && wikitext.substr(pos).starts_with("<!--")) {
            const std::size_t end_c = wikitext.find("-->", pos + 4u);
            pos = (end_c == std::string_view::npos) ? wikitext.size() : (end_c + 3u);
            continue;
        }
        break;
    }

    if (!startsWithCaseInsensitive(wikitext.substr(pos), "#redirect")) {
        return {};
    }
    pos += 9u;
    while (pos < wikitext.size() && (isAsciiSpace(wikitext[pos]) || wikitext[pos] == ':')) {
        ++pos;
    }

    const std::size_t open = wikitext.find("[[", pos);
    if (open == std::string_view::npos) {
        return {};
    }
    const std::size_t newline = wikitext.find('\n', pos);
    if (newline != std::string_view::npos && open > newline) {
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
    target = trimAscii(target);
    if (!target.empty() && target.front() == ':') {
        target = trimAscii(target.substr(1u));
    }
    return core::normalizeMediaWikiTitle(target);
}

ConvertedArticle convertSimpleWikiArticle(
    std::string_view title,
    std::string_view wikitext,
    const RedirectResolver& resolver) {
    ConvertedArticle out;

    if (startsWithCaseInsensitive(title, "list of ") ||
        startsWithCaseInsensitive(title, "index of ") ||
        startsWithCaseInsensitive(title, "timeline of ") ||
        startsWithCaseInsensitive(title, "glossary of ")) {
        out.flags |= core::NodeFlags::kListPage;
    }

    if (containsCaseInsensitive(title, "(disambiguation)")) {
        out.flags |= core::NodeFlags::kDisambiguation;
    }

    bool found_disambig_magic = false;
    const std::string comment_stripped = stripCommentsAndRefs(wikitext, found_disambig_magic);
    if (found_disambig_magic || detectDisambiguationTemplates(comment_stripped)) {
        out.flags |= core::NodeFlags::kDisambiguation;
    }

    // Extract [[Category:...]] anywhere in page (including after footers) and remove from body.
    const std::string body = extractAndStripCategories(comment_stripped, out.raw_categories);
    out.categories_json = nlohmann::json(out.raw_categories).dump();

    ConvertContext ctx{
        .article_title = title,
        .resolver = resolver,
        .html = {},
        .plain = {},
        .toc = {},
        .used_anchors = {},
        .seen_targets = {},
        .resolved_targets = {},
        .had_raw_links = false,
        .stop_links = false,
    };

    // Split body into lines while collapsing top-level multi-line {{...}} template blocks
    // cleanly before line parsing, or handling multi-line {{...}} directly.
    // To keep multi-line {{Infobox ...}} intact across newlines, render top-level line blocks cleanly.
    std::vector<std::string_view> lines;
    {
        std::size_t line_start = 0u;
        while (line_start <= body.size()) {
            const std::size_t nl = body.find('\n', line_start);
            if (nl == std::string_view::npos) {
                lines.push_back(std::string_view(body).substr(line_start));
                break;
            }
            lines.push_back(std::string_view(body).substr(line_start, nl - line_start));
            line_start = nl + 1u;
        }
    }

    std::vector<char> list_stack;  // 'u' = <ul>, 'o' = <ol>
    bool in_paragraph = false;
    std::string para_html;
    std::string para_plain;

    auto closeParagraph = [&]() {
        if (in_paragraph) {
            cleanRenderedArtifacts(para_html, true);
            cleanRenderedArtifacts(para_plain, false);
            const std::string_view p_trimmed = trimAscii(para_html);
            if (!p_trimmed.empty()) {
                ctx.html.append("<p>");
                ctx.html.append(p_trimmed);
                ctx.html.append("</p>");
                appendPlainTextWord(ctx.plain, trimAscii(para_plain));
                ensurePlainNewline(ctx.plain);
            }
            para_html.clear();
            para_plain.clear();
            in_paragraph = false;
        }
    };

    auto closeListsTo = [&](std::size_t target_depth) {
        while (list_stack.size() > target_depth) {
            const char kind = list_stack.back();
            list_stack.pop_back();
            ctx.html.append(kind == 'o' ? "</ol>" : "</ul>");
        }
        if (target_depth == 0u) {
            ensurePlainNewline(ctx.plain);
        }
    };

    std::size_t line_idx = 0u;
    while (line_idx < lines.size()) {
        const std::string_view raw_line = lines[line_idx];
        const std::string_view trimmed = trimAscii(raw_line);

        if (trimmed.empty()) {
            closeParagraph();
            closeListsTo(0u);
            ++line_idx;
            continue;
        }

        // Heading == ... ==
        if (const HeadingMatch hdr = parseHeadingLine(trimmed); hdr.level > 0) {
            closeParagraph();
            closeListsTo(0u);

            std::string h_html;
            std::string h_plain;
            // Temporarily evaluate heading without mutating graph links if it's a footer heading.
            ConvertContext probe_ctx{
                .article_title = title,
                .resolver = RedirectResolver{},
                .html = {},
                .plain = {},
                .toc = {},
                .used_anchors = {},
                .seen_targets = {},
                .resolved_targets = {},
                .had_raw_links = false,
                .stop_links = true,
            };
            renderInlineWikitext(hdr.content, probe_ctx, h_html, h_plain);
            cleanRenderedArtifacts(h_plain, false);
            const std::string_view clean_title = trimAscii(h_plain);

            if (isFooterHeadingTitle(clean_title)) {
                // Footer boundary safeguard: stop body and graph link extraction here.
                break;
            }

            if (!clean_title.empty()) {
                const std::string anchor = slugifyAnchor(clean_title, ctx.used_anchors);
                std::string real_h_html;
                std::string real_h_plain;
                renderInlineWikitext(hdr.content, ctx, real_h_html, real_h_plain);
                cleanRenderedArtifacts(real_h_html, true);
                cleanRenderedArtifacts(real_h_plain, false);

                if (!trimAscii(real_h_html).empty()) {
                    ctx.html.append(std::format("<h{} id=\"{}\">", hdr.level, anchor));
                    ctx.html.append(real_h_html);
                    ctx.html.append(std::format("</h{}>", hdr.level));

                    ctx.toc.push_back(TocEntry{
                        .level = hdr.level,
                        .id = anchor,
                        .title = std::string(trimAscii(real_h_plain)),
                    });
                    appendPlainTextWord(ctx.plain, trimAscii(real_h_plain));
                    ensurePlainNewline(ctx.plain);
                }
            }
            ++line_idx;
            continue;
        }

        // Horizontal rule
        if (trimmed.starts_with("----")) {
            closeParagraph();
            closeListsTo(0u);
            ctx.html.append("<hr/>");
            ++line_idx;
            continue;
        }

        // Multi-line MediaWiki table {| ... |}
        if (trimmed.starts_with("{|")) {
            closeParagraph();
            closeListsTo(0u);
            renderWikiTable(lines, line_idx, ctx);
            continue;
        }

        // Top-level leading & chained template blocks {{ ... }} (including {{Short}}{{Infobox ...}})
        // and mid-line multi-line {{ ... }} spans across newlines.
        {
            std::string_view cur = trimmed;
            bool consumed_any = false;
            bool finished_line = false;

            while (cur.starts_with("{{") && !cur.starts_with("{{{")) {
                const std::size_t body_offset =
                    static_cast<std::size_t>(cur.data() - body.data());
                const std::size_t close_braces = findMatchingBraces(body, body_offset);
                if (close_braces == std::string_view::npos) {
                    break;
                }
                const std::string_view tmpl_inner = std::string_view(body).substr(
                    body_offset + 2u, close_braces - (body_offset + 2u));
                const std::string_view rest_of_body =
                    std::string_view(body).substr(close_braces + 2u);
                const std::size_t next_nl = rest_of_body.find('\n');
                const std::string_view rest_of_line =
                    (next_nl == std::string_view::npos)
                        ? rest_of_body
                        : rest_of_body.substr(0u, next_nl);
                const std::string_view rest_trimmed = trimAscii(rest_of_line);
                const bool spans_multiple_lines = tmpl_inner.contains('\n');
                const bool chained_template =
                    rest_trimmed.starts_with("{{") && !rest_trimmed.starts_with("{{{");
                const bool alone_on_line = spans_multiple_lines || rest_trimmed.empty();

                if (!spans_multiple_lines && !alone_on_line && !chained_template) {
                    break;
                }

                closeParagraph();
                closeListsTo(0u);
                renderTemplate(tmpl_inner, ctx, ctx.html, ctx.plain, true, 0);
                consumed_any = true;
                if (ctx.stop_links) {
                    finished_line = true;
                    break;
                }

                const char* close_end_ptr = body.data() + close_braces + 2u;
                while (line_idx < lines.size() &&
                       (lines[line_idx].data() + lines[line_idx].size()) <= close_end_ptr) {
                    ++line_idx;
                }
                if (line_idx < lines.size() && lines[line_idx].data() < close_end_ptr) {
                    const std::size_t consumed =
                        static_cast<std::size_t>(close_end_ptr - lines[line_idx].data());
                    cur = trimAscii(
                        lines[line_idx].substr(std::min(consumed, lines[line_idx].size())));
                    if (cur.empty()) {
                        ++line_idx;
                        finished_line = true;
                        break;
                    }
                } else {
                    finished_line = true;
                    break;
                }
            }

            if (ctx.stop_links) {
                break;
            }
            if (finished_line) {
                continue;
            }
            if (consumed_any && !cur.empty()) {
                in_paragraph = true;
                renderInlineWikitext(cur, ctx, para_html, para_plain);
                if (ctx.stop_links) {
                    break;
                }
                ++line_idx;
                continue;
            }

            // Check for a mid-line {{ ... }} that spans across a newline.
            std::size_t search_pos = 0u;
            bool handled_midline_multiline = false;
            while (search_pos < cur.size()) {
                const std::size_t rel_open = cur.find("{{", search_pos);
                if (rel_open == std::string_view::npos) {
                    break;
                }
                if (rel_open + 2u < cur.size() && cur[rel_open + 2u] == '{') {
                    search_pos = rel_open + 3u;
                    continue;
                }
                const std::size_t body_offset =
                    static_cast<std::size_t>(cur.data() + rel_open - body.data());
                const std::size_t line_end_offset =
                    static_cast<std::size_t>(cur.data() + cur.size() - body.data());
                const std::size_t close_braces = findMatchingBraces(body, body_offset);
                if (close_braces != std::string_view::npos && close_braces >= line_end_offset) {
                    const std::string_view prefix = trimAscii(cur.substr(0u, rel_open));
                    if (!prefix.empty()) {
                        closeListsTo(0u);
                        if (!in_paragraph) {
                            in_paragraph = true;
                        } else {
                            para_html.push_back(' ');
                            appendPlainTextWord(para_plain, " ");
                        }
                        renderInlineWikitext(prefix, ctx, para_html, para_plain);
                    }
                    closeParagraph();
                    closeListsTo(0u);
                    const std::string_view tmpl_inner = std::string_view(body).substr(
                        body_offset + 2u, close_braces - (body_offset + 2u));
                    renderTemplate(tmpl_inner, ctx, ctx.html, ctx.plain, true, 0);

                    const char* close_end_ptr = body.data() + close_braces + 2u;
                    while (line_idx < lines.size() &&
                           (lines[line_idx].data() + lines[line_idx].size()) <= close_end_ptr) {
                        ++line_idx;
                    }
                    if (line_idx < lines.size() && lines[line_idx].data() < close_end_ptr) {
                        const std::size_t consumed =
                            static_cast<std::size_t>(close_end_ptr - lines[line_idx].data());
                        const std::string_view tail = trimAscii(
                            lines[line_idx].substr(std::min(consumed, lines[line_idx].size())));
                        if (!tail.empty() && !ctx.stop_links) {
                            in_paragraph = true;
                            renderInlineWikitext(tail, ctx, para_html, para_plain);
                        }
                        ++line_idx;
                    }
                    handled_midline_multiline = true;
                    break;
                }
                search_pos = rel_open + 2u;
            }
            if (ctx.stop_links) {
                break;
            }
            if (handled_midline_multiline) {
                continue;
            }
        }

        // Lists (* or #)
        if (trimmed.front() == '*' || trimmed.front() == '#') {
            closeParagraph();
            std::size_t depth = 0u;
            while (depth < trimmed.size() &&
                   (trimmed[depth] == '*' || trimmed[depth] == '#') &&
                   depth < 4u) {
                ++depth;
            }
            const char desired = (trimmed[depth - 1u] == '#') ? 'o' : 'u';
            const std::string_view item_text = trimAscii(trimmed.substr(depth));

            std::string li_html;
            std::string li_plain;
            renderInlineWikitext(item_text, ctx, li_html, li_plain);
            cleanRenderedArtifacts(li_html, true);
            cleanRenderedArtifacts(li_plain, false);

            if (!trimAscii(li_html).empty()) {
                while (list_stack.size() > depth) {
                    const char kind = list_stack.back();
                    list_stack.pop_back();
                    ctx.html.append(kind == 'o' ? "</ol>" : "</ul>");
                }
                if (list_stack.size() == depth && !list_stack.empty() && list_stack.back() != desired) {
                    const char prev = list_stack.back();
                    list_stack.pop_back();
                    ctx.html.append(prev == 'o' ? "</ol>" : "</ul>");
                }
                while (list_stack.size() < depth) {
                    list_stack.push_back(desired);
                    ctx.html.append(desired == 'o' ? "<ol>" : "<ul>");
                }

                ctx.html.append("<li>");
                ctx.html.append(li_html);
                ctx.html.append("</li>");
                appendPlainTextWord(ctx.plain, trimAscii(li_plain));
                ensurePlainNewline(ctx.plain);
            }
            ++line_idx;
            continue;
        }

        // Definition / indented lines (: or ;)
        if (trimmed.front() == ':' || trimmed.front() == ';') {
            closeParagraph();
            closeListsTo(0u);
            const bool is_term = (trimmed.front() == ';');
            std::string_view content = trimmed.substr(1u);
            while (!content.empty() && (content.front() == ':' || content.front() == ' ')) {
                content.remove_prefix(1u);
            }
            std::string def_html;
            std::string def_plain;
            renderInlineWikitext(content, ctx, def_html, def_plain);
            cleanRenderedArtifacts(def_html, true);
            cleanRenderedArtifacts(def_plain, false);
            if (!trimAscii(def_html).empty()) {
                ctx.html.append(is_term ? "<p><b>" : "<blockquote>");
                ctx.html.append(def_html);
                ctx.html.append(is_term ? "</b></p>" : "</blockquote>");
                appendPlainTextWord(ctx.plain, trimAscii(def_plain));
                ensurePlainNewline(ctx.plain);
            }
            ++line_idx;
            continue;
        }

        // Standard paragraph text line
        closeListsTo(0u);
        if (!in_paragraph) {
            in_paragraph = true;
        } else {
            para_html.push_back(' ');
            appendPlainTextWord(para_plain, " ");
        }
        renderInlineWikitext(trimmed, ctx, para_html, para_plain);
        if (ctx.stop_links) {
            break;
        }
        ++line_idx;
    }

    closeParagraph();
    closeListsTo(0u);

    nlohmann::json toc_arr = nlohmann::json::array();
    for (const TocEntry& entry : ctx.toc) {
        toc_arr.push_back({
            {"level", entry.level},
            {"id", entry.id},
            {"title", entry.title},
        });
    }

    while (!ctx.plain.empty() && isAsciiSpace(ctx.plain.back())) {
        ctx.plain.pop_back();
    }

    out.html_body = std::move(ctx.html);
    out.plain_text = std::move(ctx.plain);
    out.toc_json = toc_arr.dump();
    out.resolved_targets = std::move(ctx.resolved_targets);
    out.had_raw_links = ctx.had_raw_links;
    if (out.had_raw_links) {
        out.flags |= core::NodeFlags::kHadRawLinks;
    }

    return out;
}

}  // namespace wiki::etl
