#include "xweb/text_measurer.h"

#include <cstring>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_TRUETYPE_TABLES_H

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <fontconfig/fontconfig.h>

#include "xrender/font_manager.h"

namespace fbx::xweb {

using fbx::xrender::FontManager;

namespace {

fbx::xrender::FontWeight weightOf(int w) {
    return static_cast<fbx::xrender::FontWeight>(std::clamp((w + 50) / 100 * 100, 100, 900));
}

fbx::xrender::FontStyle styleOf(bool italic) {
    return italic ? fbx::xrender::FontStyle::Italic : fbx::xrender::FontStyle::Normal;
}

// ── Web fonts ─────────────────────────────────────────────────────────────────

constexpr uint64_t kMaxFontBytes = 256ull * 1024 * 1024;
// (Subset fonts come in many faces: Pretendard's Korean is 92 to a weight, and
// hani.co.kr wanted 30 of them for its three weights before its 800 bold headlines.)
constexpr size_t kMaxWantedFaces = 192;

struct FontData {
    uint32_t id = 0;
    std::shared_ptr<const std::string> bytes;
    float opsz_min = 0, opsz_max = 0;   // its optical-size axis's range (none: both 0)
};

// Some font with an optical-size axis has come: then which faces draw a font depend on its
// size too (Inter 4's narrower at 60px than at 14px: signal.org's "Speak Freely" fitted
// on one line in Chromium and took two here).
bool g_any_optical = false;

// What a font's optical size is at this size, in CSS pixels (as Chromium's
// font-optical-sizing: auto has it), to the nearest pixel: 0 if none would be.
int opticalKey(float size) { return g_any_optical ? static_cast<int>(std::lround(std::clamp(size, 1.0f, 1000.0f))) : 0; }

std::vector<WebFontFace> g_faces;
std::map<std::string, std::vector<size_t>> g_families;   // lower-case name to indexes in g_faces
std::unordered_map<std::string, FontData> g_font_data;   // by URL; across pages
uint64_t g_font_bytes = 0;
uint32_t g_next_font_data = 1;
uint64_t g_fonts_generation = 1;                         // moves when what text looks like may have

std::string lowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

uint32_t nextCodePoint(std::string_view s, size_t& i) {
    const auto b = static_cast<unsigned char>(s[i]);
    const size_t len = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 1;
    if (len == 1 || i + len > s.size()) {
        ++i;
        return b;
    }
    uint32_t cp = b & (0xFF >> (len + 1));
    for (size_t k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    i += len;
    return cp;
}

bool coversCodePoint(const WebFontFace& f, uint32_t cp) {
    if (f.ranges.empty()) return true;
    return std::any_of(f.ranges.begin(), f.ranges.end(), [cp](const auto& r) { return cp >= r.first && cp <= r.second; });
}

// How close a face's weight is to the one asked for, by the CSS font-matching order:
// lower is better. Inside its range is exact.
int weightDistance(const WebFontFace& f, int want) {
    if (want >= f.weight_min && want <= f.weight_max) return 0;
    const bool below = f.weight_max < want;
    const int gap = below ? want - f.weight_max : f.weight_min - want;
    // 400 looks up to 500 first, then down, then up; below that down first; above 500 up first.
    if (want >= 400 && want <= 500) {
        if (!below && f.weight_min <= 500) return gap;
        return below ? 1000 + gap : 2000 + gap;
    }
    if (want < 400) return below ? gap : 1000 + gap;
    return below ? 1000 + gap : gap;
}

// The faces of a family that answer to this weight and style: the closest, all of them,
// because a family split by unicode-range has several of equal standing.
std::vector<size_t> matchingFaces(const std::vector<size_t>& family, int weight, bool italic) {
    bool have_style = false;
    for (const size_t i : family) have_style = have_style || g_faces[i].italic == italic;
    int best = INT32_MAX;
    std::vector<size_t> out;
    for (const size_t i : family) {
        const WebFontFace& f = g_faces[i];
        if (have_style && f.italic != italic) continue;
        const int d = weightDistance(f, weight);
        if (d < best) {
            best = d;
            out.clear();
        }
        if (d == best) out.push_back(i);
    }
    return out;
}

const FontData* dataFor(const WebFontFace& f) {
    for (const std::string& src : f.sources) {
        const auto it = g_font_data.find(src);
        if (it != g_font_data.end()) return &it->second;
    }
    return nullptr;
}

// This face as the font manager has it, opened for this weight and style.
std::string webFaceFamily(const WebFontFace& f, const FontData& data, int weight, bool italic, int optical, uint32_t cp) {
    // The weight its axis is set to: the one asked for, within the face's range. One
    // variable font under several families each of a weight (tistory.com's Pretendard-Black
    // is PretendardVariable at 900) is a face for each: the name says which.
    const int axis = std::clamp(weight, f.weight_min, f.weight_max);
    std::string name = "xweb:" + std::to_string(data.id) + (axis != weight ? "@" + std::to_string(axis) : "");
    // A face for each optical size it has, within its axis's range.
    float opsz = 0;
    if (data.opsz_max > 0 && optical > 0) {
        opsz = std::clamp(static_cast<float>(optical), data.opsz_min, data.opsz_max);
        name += "#" + std::to_string(static_cast<int>(std::lround(opsz)));
    }
    const auto* face = FontManager::addMemoryFace(name, weightOf(weight), styleOf(italic), data.bytes, weightOf(axis), opsz);
    if (!face || !FT_Get_Char_Index(face->ft_face_, cp)) return {};
    return name;
}

// Splits a family list, trimming: "a, b" into "a" and "b".
std::vector<std::string> familyNames(const std::string& list) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= list.size()) {
        const size_t comma = list.find(',', start);
        std::string name = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const size_t a = name.find_first_not_of(" \t");
        out.push_back(a == std::string::npos ? std::string{} : name.substr(a, name.find_last_not_of(" \t") - a + 1));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

// A family name that isn't a web font, if we have such a thing. Fontconfig always answers
// with something, so a name counts only if the font it picks goes by that name.
std::optional<std::string> ordinaryFamily(const std::string& name) {
    static std::unordered_map<std::string, std::optional<std::string>> cache;
    const auto cached = cache.find(name);
    if (cached != cache.end()) return cached->second;
    const std::string key = lowerAscii(name);
    const auto installed = [&] {
        FcPattern* pattern = FcNameParse(reinterpret_cast<const FcChar8*>(""));
        if (!pattern) return false;
        FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>(name.c_str()));
        FcConfigSubstitute(nullptr, pattern, FcMatchPattern);
        FcDefaultSubstitute(pattern);
        FcResult result = FcResultNoMatch;
        FcPattern* match = FcFontMatch(nullptr, pattern, &result);
        bool found = false;
        if (match) {
            // Bitmap fonts don't count: they exist at a few sizes only.
            FcBool scalable = FcFalse;
            FcPatternGetBool(match, FC_SCALABLE, 0, &scalable);
            FcChar8* family = nullptr;
            for (int i = 0; scalable && !found && FcPatternGetString(match, FC_FAMILY, i, &family) == FcResultMatch; ++i)
                found = lowerAscii(reinterpret_cast<const char*>(family)) == key;
            FcPatternDestroy(match);
        }
        FcPatternDestroy(pattern);
        return found;
    };
    std::optional<std::string> out;
    if (key == "serif" || key == "sans-serif" || key == "monospace" || key == "cursive" || key == "fantasy") out = key;
    else if (key == "system-ui" || key == "ui-sans-serif") out = "sans-serif";
    else if (key == "ui-monospace") out = "monospace";
    else if (key == "ui-serif") out = "serif";
    else if (!name.empty() && installed()) out = name;
    cache.emplace(name, out);
    return out;
}

// The families text is drawn with, by number: compared and hashed for every character and
// word measured.
std::vector<std::string> g_drawn_families;
std::unordered_map<std::string, uint32_t> g_drawn_ids;

uint32_t drawnId(const std::string& family) {
    const auto [it, added] = g_drawn_ids.try_emplace(family, static_cast<uint32_t>(g_drawn_families.size()));
    if (added) g_drawn_families.push_back(family);
    return it->second;
}

// What draws each character asked about so far, in one font as CSS has it.
struct SpecRuns {
    std::string family;
    int weight = 0;
    bool italic = false;
    int optical = 0;
    std::unordered_map<uint32_t, uint32_t> drawn;   // by code point
};
std::unordered_map<std::string, std::unique_ptr<SpecRuns>> g_spec_runs;
SpecRuns* g_last_spec = nullptr;

SpecRuns& specRuns(const FontSpec& spec) {
    const int optical = opticalKey(spec.size);
    if (g_last_spec && g_last_spec->weight == spec.weight && g_last_spec->italic == spec.italic && g_last_spec->optical == optical &&
        g_last_spec->family == spec.family)
        return *g_last_spec;
    std::unique_ptr<SpecRuns>& at =
        g_spec_runs[spec.family + '\x01' + std::to_string(spec.weight) + (spec.italic ? 'i' : 'n') + (optical ? "@" + std::to_string(optical) : "")];
    if (!at) at = std::make_unique<SpecRuns>(SpecRuns{spec.family, spec.weight, spec.italic, optical, {}});
    g_last_spec = at.get();
    return *at;
}

std::set<size_t> g_missing;   // faces asked of, and not here (takeMissingWebFonts)

// What draws this character: the first family in the list that can.
uint32_t drawnForCodePoint(const FontSpec& spec, SpecRuns& runs, uint32_t cp) {
    const auto cached = runs.drawn.find(cp);
    if (cached != runs.drawn.end()) return cached->second;

    std::string found;
    bool waits = false;   // for a face that may have it: only that one is asked for
    for (const std::string& name : familyNames(spec.family)) {
        const auto family = g_families.find(lowerAscii(name));
        if (family != g_families.end()) {
            const std::vector<size_t> faces = matchingFaces(family->second, spec.weight, spec.italic);
            // The last rule to cover a character wins it.
            for (auto it = faces.rbegin(); it != faces.rend() && found.empty(); ++it) {
                const WebFontFace& f = g_faces[*it];
                if (!coversCodePoint(f, cp)) continue;
                const FontData* data = dataFor(f);
                if (data) found = webFaceFamily(f, *data, spec.weight, spec.italic, runs.optical, cp);
                else if (!std::exchange(waits, true)) g_missing.insert(*it);
            }
            if (!found.empty()) break;
        } else if (std::optional<std::string> ordinary = ordinaryFamily(name)) {
            // Which glyphs it has is left to the font manager's own fallback.
            found = std::move(*ordinary);
            break;
        }
    }
    if (found.empty()) found = "sans-serif";
    const uint32_t id = drawnId(found);
    runs.drawn.emplace(cp, id);
    return id;
}

const std::string& familyForCodePoint(const FontSpec& spec, uint32_t cp) { return g_drawn_families[drawnForCodePoint(spec, specRuns(spec), cp)]; }

void forgetRuns() {
    g_last_spec = nullptr;
    g_spec_runs.clear();
}

struct DrawnRun {
    size_t begin = 0, end = 0;
    uint32_t family = 0;
};

void drawnRuns(std::string_view utf8, const FontSpec& font, std::vector<DrawnRun>& out) {
    out.clear();
    if (g_faces.empty()) {
        out.push_back({0, utf8.size(), drawnId(fontFamilyFor(font.family))});
        return;
    }
    SpecRuns& runs = specRuns(font);
    for (size_t i = 0; i < utf8.size();) {
        const size_t at = i;
        const uint32_t cp = nextCodePoint(utf8, i);
        // Spaces go with what's around them, unless nothing is yet, or that's a piece of a
        // web font without them: a font split by unicode-range (hani.co.kr's Pretendard, its
        // Hangul in ninety files) has its space in one piece, and the others drew it as a
        // missing letter, a whole em wide, between every two words.
        const bool blank = cp == ' ' || cp == '\t' || cp == '\n' || cp == 0xA0;
        const uint32_t family = drawnForCodePoint(font, runs, cp);
        if (blank && !out.empty() && (out.back().family == family || !g_drawn_families[out.back().family].starts_with("xweb:"))) {
            out.back().end = i;
            continue;
        }
        if (!out.empty() && out.back().family == family) out.back().end = i;
        else out.push_back({at, i, family});
    }
    if (out.empty()) out.push_back({0, utf8.size(), drawnForCodePoint(font, runs, ' ')});
}

FT_Face faceFor(const FontSpec& f) {
    // The last few asked about: layout asks about the same font for run after run (each
    // through the family list and the font manager's lock, a tenth of a layout).
    struct Recent {
        std::string family;
        int weight = 0;
        bool italic = false;
        int optical = 0;
        uint64_t generation = 0;
        FT_Face face = nullptr;
    };
    thread_local std::array<Recent, 8> recent;
    thread_local size_t next = 0;
    const int optical = opticalKey(f.size);
    for (const Recent& r : recent)
        if (r.generation == g_fonts_generation && r.weight == f.weight && r.italic == f.italic && r.optical == optical && r.family == f.family)
            return r.face;
    // A line's metrics come from the first font available, as judged by a space.
    const std::string family = g_faces.empty() ? fontFamilyFor(f.family) : familyForCodePoint(f, ' ');
    auto* face = FontManager::getFace(family, weightOf(f.weight), styleOf(f.italic));
    Recent& slot = recent[next++ % recent.size()];
    slot = {f.family, f.weight, f.italic, optical, g_fonts_generation, face ? face->ft_face_ : nullptr};
    return slot.face;
}

float scaled(FT_Short units, const FT_Face face, float size) {
    return static_cast<float>(units) * size / static_cast<float>(face->units_per_EM ? face->units_per_EM : 1000);
}

}  // namespace

// The first family in the list that's really installed. Fontconfig always answers
// with something, so a name counts only if the font it picks goes by that name.
std::string fontFamilyFor(const std::string& css_list) {
    static std::unordered_map<std::string, std::string> cache;
    const auto cached = cache.find(css_list);
    if (cached != cache.end()) return cached->second;
    std::string chosen = "sans-serif";   // what a page naming nothing we have gets
    for (const std::string& name : familyNames(css_list)) {
        if (std::optional<std::string> family = ordinaryFamily(name)) {
            chosen = std::move(*family);
            break;
        }
    }
    cache.emplace(css_list, chosen);
    return chosen;
}

void setPageWebFonts(std::vector<WebFontFace> faces) {
    if (faces == g_faces) return;   // (a sheet's come with none of its own)
    g_faces = std::move(faces);
    g_families.clear();
    g_missing.clear();
    for (size_t i = 0; i < g_faces.size(); ++i) g_families[g_faces[i].family].push_back(i);
    forgetRuns();
    ++g_fonts_generation;
}

std::vector<WebFontFace> wantedWebFonts(const Document& doc, const StyledDocument& styles) {
    std::vector<WebFontFace> out;
    if (g_faces.empty()) return out;
    std::map<size_t, size_t> wanted;   // face → how many characters asked it
    std::unordered_set<std::string> seen;
    const auto ask = [&](const ComputedStyle& s, std::string_view text) {
        const std::string key_base = s.font_family + '\x01' + std::to_string(s.font_weight) + (s.italic ? 'i' : 'n');
        const auto one = [&](uint32_t cp) {
            if (!seen.insert(key_base + std::to_string(cp)).second) return;
            for (const std::string& name : familyNames(s.font_family)) {
                const auto family = g_families.find(lowerAscii(name));
                if (family == g_families.end()) {
                    if (ordinaryFamily(name)) break;
                    continue;
                }
                const std::vector<size_t> faces = matchingFaces(family->second, s.font_weight, s.italic);
                bool covered = false;
                for (auto it = faces.rbegin(); it != faces.rend(); ++it) {
                    if (!coversCodePoint(g_faces[*it], cp)) continue;
                    ++wanted[*it];
                    covered = true;
                    break;
                }
                if (covered) break;
            }
        };
        one(' ');
        for (size_t i = 0; i < text.size();) one(nextCodePoint(text, i));
    };
    std::vector<const Node*> todo{doc.root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (const ComputedStyle* s = styles.styleOf(n)) {
            if (s->display != Display::None) {
                for (const Node* k : n->children)
                    if (k->type == NodeType::Text) ask(*s, k->data);
                if (const ComputedStyle* b = styles.beforeOf(n)) ask(*b, b->content);
                if (const ComputedStyle* a = styles.afterOf(n)) ask(*a, a->content);
            } else {
                continue;   // nothing below shows
            }
        }
        for (const Node* k : n->children)
            if (k->type == NodeType::Element) todo.push_back(k);
    }
    // Those for the most characters first: fetched first, and the last left out.
    std::vector<std::pair<size_t, size_t>> order(wanted.begin(), wanted.end());
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (const auto& [i, uses] : order) {
        if (out.size() >= kMaxWantedFaces) break;
        out.push_back(g_faces[i]);
    }
    return out;
}

std::vector<WebFontFace> takeMissingWebFonts() {
    std::vector<WebFontFace> out;
    for (const size_t i : std::exchange(g_missing, {}))
        if (!dataFor(g_faces[i])) out.push_back(g_faces[i]);
    return out;
}

bool webFontUsable(const std::shared_ptr<const std::string>& bytes) {
    if (!bytes || bytes->empty()) return false;
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib)) return false;
    FT_Face face = nullptr;
    const bool ok = !FT_New_Memory_Face(lib, reinterpret_cast<const FT_Byte*>(bytes->data()), static_cast<FT_Long>(bytes->size()), 0, &face) && FT_IS_SCALABLE(face);
    if (face) FT_Done_Face(face);
    FT_Done_FreeType(lib);
    return ok;
}

// A font's optical-size axis's range, if it's a variable font with one.
static void opticalRange(const std::string& bytes, float& lo, float& hi) {
    lo = hi = 0;
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib)) return;
    FT_Face face = nullptr;
    if (!FT_New_Memory_Face(lib, reinterpret_cast<const FT_Byte*>(bytes.data()), static_cast<FT_Long>(bytes.size()), 0, &face) &&
        FT_HAS_MULTIPLE_MASTERS(face)) {
        FT_MM_Var* mm = nullptr;
        if (!FT_Get_MM_Var(face, &mm)) {
            for (FT_UInt i = 0; i < mm->num_axis; ++i)
                if (mm->axis[i].tag == FT_MAKE_TAG('o', 'p', 's', 'z') && mm->axis[i].maximum > mm->axis[i].minimum) {
                    lo = static_cast<float>(mm->axis[i].minimum) / 65536.0f;
                    hi = static_cast<float>(mm->axis[i].maximum) / 65536.0f;
                }
            FT_Done_MM_Var(lib, mm);
        }
    }
    if (face) FT_Done_Face(face);
    FT_Done_FreeType(lib);
}

bool haveWebFontData(const std::string& url) { return g_font_data.count(url) != 0; }

bool addWebFontData(const std::string& url, std::shared_ptr<const std::string> bytes) {
    if (!bytes || g_font_data.count(url)) return true;
    if (g_font_bytes + bytes->size() > kMaxFontBytes) return false;
    g_font_bytes += bytes->size();
    FontData data{g_next_font_data++, std::move(bytes)};
    opticalRange(*data.bytes, data.opsz_min, data.opsz_max);
    if (data.opsz_max > 0 && !g_any_optical) {
        g_any_optical = true;
        forgetRuns();   // (each kept under no size, now one)
    }
    g_font_data[url] = std::move(data);
    // What it may draw is looked for again; the rest is drawn as it was.
    std::vector<const WebFontFace*> its;
    for (const WebFontFace& f : g_faces)
        if (std::find(f.sources.begin(), f.sources.end(), url) != f.sources.end()) its.push_back(&f);
    for (const auto& [key, runs] : g_spec_runs)
        std::erase_if(runs->drawn, [&](const auto& d) { return std::any_of(its.begin(), its.end(), [&](const WebFontFace* f) { return coversCodePoint(*f, d.first); }); });
    ++g_fonts_generation;
    return true;
}

std::vector<FontRun> fontRuns(std::string_view utf8, const FontSpec& font) {
    std::vector<DrawnRun> runs;
    drawnRuns(utf8, font, runs);
    std::vector<FontRun> out;
    out.reserve(runs.size());
    for (const DrawnRun& r : runs) out.push_back({r.begin, r.end, g_drawn_families[r.family]});
    return out;
}

namespace {

constexpr uint64_t kHashSeed = 1469598103934665603ull;
void hashIn(uint64_t& key, uint64_t v) { key = (key ^ v) * 1099511628211ull; }

// This text in this font (its family hashed already, `key`). Never 0, an empty place's.
uint64_t textKey(uint64_t key, std::string_view utf8, const FontSpec& font) {
    hashIn(key, 0x100 + static_cast<uint64_t>(static_cast<int64_t>(font.size * 64)));
    hashIn(key, 0x200 + static_cast<uint64_t>(font.weight));
    hashIn(key, font.italic ? 0x301 : 0x300);
    // The text eight bytes at a time.
    size_t i = 0;
    for (; i + 8 <= utf8.size(); i += 8) {
        uint64_t chunk;
        std::memcpy(&chunk, utf8.data() + i, 8);
        hashIn(key, chunk);
        key ^= key >> 29;
    }
    for (; i < utf8.size(); ++i) hashIn(key, static_cast<uint8_t>(utf8[i]));
    hashIn(key, 0x400 + utf8.size());
    key ^= key >> 32;
    return key ? key : 1;
}

}  // namespace

float XrenderTextMeasurer::runWidth(std::string_view utf8, const std::string& family, const FontSpec& font) {
    return FontManager::measureText(std::string(utf8), font.size, family, weightOf(font.weight), styleOf(font.italic));
}

float XrenderTextMeasurer::width(std::string_view utf8, const FontSpec& font) {
    const float w = plainWidth(utf8, font);
    if (font.letter_spacing == 0) return w;
    return w + font.letter_spacing * static_cast<float>(spacedLetters(utf8).size());
}

float XrenderTextMeasurer::plainWidth(std::string_view utf8, const FontSpec& font) {
    if (fonts_generation_ != g_fonts_generation) {
        cache_.clear();
        fonts_generation_ = g_fonts_generation;
    }
    uint64_t key = kHashSeed;
    // The family's part, as last time when it's the same one (a page's long font stacks,
    // hashed a byte at a time for every word, were most of measuring).
    if (font.family != last_family_) {
        last_family_ = font.family;
        for (const char c : font.family) hashIn(key, static_cast<uint8_t>(c));
        last_family_hash_ = key;
    }
    key = textKey(last_family_hash_, utf8, font);
    if (const float* known = cache_.find(key)) return *known;
    // Each run by what draws it: a web font come changes what draws some of them, and the
    // rest are as wide as they were (hani.co.kr's page was measured whole for each of five).
    thread_local std::vector<DrawnRun> runs;
    drawnRuns(utf8, font, runs);
    float w = 0;
    for (const DrawnRun& run : runs) {
        const std::string_view text = utf8.substr(run.begin, run.end - run.begin);
        uint64_t seed = kHashSeed;
        hashIn(seed, run.family);
        const uint64_t run_key = textKey(seed, text, font);
        if (const float* known = run_cache_.find(run_key)) {
            w += *known;
            continue;
        }
        const float run_w = runWidth(text, g_drawn_families[run.family], font);
        if (run_cache_.used > 500000) run_cache_.clear();
        run_cache_.add(run_key, run_w);
        w += run_w;
    }
    cache_.add(key, w);
    return w;
}

// Open addressing, a power of two places: a word's width found in a probe or two.
const float* XrenderTextMeasurer::Widths::find(uint64_t key) const {
    if (places.empty()) return nullptr;
    for (size_t j = key & (places.size() - 1); places[j].first; j = (j + 1) & (places.size() - 1))
        if (places[j].first == key) return &places[j].second;
    return nullptr;
}

void XrenderTextMeasurer::Widths::add(uint64_t key, float w) {
    if (used * 2 >= places.size()) {
        std::vector<std::pair<uint64_t, float>> old(std::max<size_t>(4096, places.size() * 2));
        old.swap(places);
        used = 0;
        for (const auto& [k, v] : old)
            if (k) add(k, v);
    }
    size_t j = key & (places.size() - 1);
    while (places[j].first) j = (j + 1) & (places.size() - 1);
    places[j] = {key, w};
    ++used;
}

void XrenderTextMeasurer::Widths::clear() {
    places.clear();
    used = 0;
}

// Whole pixels, as browsers use them: pages' line heights come out the same, and
// otherwise the fractions add up down a long document.
float XrenderTextMeasurer::ascent(const FontSpec& font) {
    const FT_Face face = faceFor(font);
    return std::round(face ? scaled(face->ascender, face, font.size) : font.size * 0.8f);
}

float XrenderTextMeasurer::descent(const FontSpec& font) {
    const FT_Face face = faceFor(font);
    return std::round(face ? -scaled(face->descender, face, font.size) : font.size * 0.2f);
}

float XrenderTextMeasurer::lineGap(const FontSpec& font) {
    const FT_Face face = faceFor(font);
    return face ? std::round(std::max(0.0f, scaled(static_cast<FT_Short>(face->height - face->ascender + face->descender), face, font.size))) : 0.0f;
}

float XrenderTextMeasurer::averageCharWidth(const FontSpec& font) {
    const FT_Face face = faceFor(font);
    const auto* os2 = face ? static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(face, FT_SFNT_OS2)) : nullptr;
    if (!os2 || os2->xAvgCharWidth <= 0) return 0.0f;
    // Rounded when that makes it wider, as Chromium's comes out.
    const float w = scaled(os2->xAvgCharWidth, face, font.size);
    return std::max(w, std::round(w));
}

float XrenderTextMeasurer::maxCharWidth(const FontSpec& font) {
    const FT_Face face = faceFor(font);
    if (!face || !FT_IS_SCALABLE(face)) return 0.0f;
    return std::round(std::max(0.0f, scaled(face->bbox.xMax, face, font.size) - scaled(face->bbox.xMin, face, font.size)));
}

}  // namespace fbx::xweb
