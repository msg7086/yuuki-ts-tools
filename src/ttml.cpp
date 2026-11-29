#include "ttml.hpp"
#include <tinyxml2.h>

#include <algorithm>
#include <charconv>
#include <limits>
#include <cmath>
#include <sstream>
#include <locale>
#include <set>
#include <stdexcept>
#ifdef TS_TOOLS_USE_STRTOD_L
#include <cerrno>
#include <stdlib.h>
#include <xlocale.h>
#endif

namespace ts_tools {
namespace {
using namespace tinyxml2;
constexpr std::string_view tt_ns = "http://www.w3.org/ns/ttml";
constexpr std::string_view parameter_ns = "http://www.w3.org/ns/ttml#parameter";
constexpr std::string_view xml_ns = "http://www.w3.org/XML/1998/namespace";
constexpr Time infinity = std::numeric_limits<Time>::max();

std::string_view local(std::string_view name) {
    const auto pos = name.find(':');
    return pos == name.npos ? name : name.substr(pos + 1);
}
std::string_view uri(const XMLElement* element, std::string_view name, bool attribute = false) {
    const auto colon = name.find(':');
    if (colon == name.npos && attribute) return {};
    const auto prefix = colon == name.npos ? std::string_view{} : name.substr(0, colon);
    if (prefix == "xml") return xml_ns;
    const std::string key = prefix.empty() ? "xmlns" : "xmlns:" + std::string(prefix);
    for (const XMLNode* node = element; node; node = node->Parent())
        if (const auto* e = node->ToElement())
            if (const char* value = e->Attribute(key.c_str())) return value;
    return {};
}
const char* attribute(const XMLElement* e, std::string_view name, std::string_view ns) {
    for (const auto* a = e->FirstAttribute(); a; a = a->Next())
        if (local(a->Name()) == name && uri(e, a->Name(), true) == ns) return a->Value();
    return nullptr;
}
Time add(Time a, Time b) {
    if (a > infinity - b) throw std::runtime_error("TTML time overflow");
    return a + b;
}
int64_t integer(std::string_view text) {
    int64_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || result.ec != std::errc{} || result.ptr != text.data() + text.size() || value < 0)
        throw std::runtime_error("Invalid TTML number: " + std::string(text));
    return value;
}
// Decimal arithmetic, with one rounding step to microseconds. No cumulative floating point drift.
Time decimal(std::string_view text, int64_t scale_num, int64_t scale_den = 1) {
    const size_t dot = text.find('.');
    const auto whole = dot == text.npos ? text : text.substr(0, dot);
    const auto fraction = dot == text.npos ? std::string_view{} : text.substr(dot + 1);
    if (fraction.size() > 9 || (dot != text.npos && fraction.empty()))
        throw std::runtime_error("Unsupported TTML decimal precision");
    int64_t divisor = 1;
    for (size_t i = 0; i < fraction.size(); ++i) divisor *= 10;
    const int64_t w = whole.empty() && !fraction.empty() ? 0 : integer(whole);
    const int64_t f = fraction.empty() ? 0 : integer(fraction);
    if (w > (infinity - f) / divisor || divisor > infinity / scale_den)
        throw std::runtime_error("TTML time overflow");
    const int64_t numerator = w * divisor + f, denominator = divisor * scale_den;
    const int64_t quotient = numerator / denominator, remainder = numerator % denominator;
    if (quotient > infinity / scale_num || remainder > (infinity - denominator / 2) / scale_num)
        throw std::runtime_error("TTML time overflow");
    return add(quotient * scale_num, (remainder * scale_num + denominator / 2) / denominator);
}
struct Rates {
    int64_t frame_num = 30, frame_den = 1, nominal_frame = 30, subframe = 1;
    int64_t tick_num = 1, tick_den = 1;
};
Time parse_time(std::string_view text, const Rates& rates) {
    if (text.find(':') != text.npos) {
        std::vector<std::string_view> fields;
        for (size_t from = 0;;) {
            const size_t end = text.find(':', from);
            fields.push_back(text.substr(from, end == text.npos ? end : end - from));
            if (end == text.npos) break;
            from = end + 1;
        }
        if (fields.size() != 3 && fields.size() != 4) throw std::runtime_error("Invalid TTML clock time");
        if (integer(fields[1]) >= 60 || decimal(fields[2], 1000000) >= 60000000)
            throw std::runtime_error("TTML minute/second out of range");
        Time result = add(decimal(fields[0], 3600000000LL), decimal(fields[1], 60000000));
        result = add(result, decimal(fields[2], 1000000));
        if (fields.size() == 4) {
            if (fields[2].find('.') != text.npos) throw std::runtime_error("Invalid TTML frame clock");
            const size_t dot = fields[3].find('.');
            const int64_t frame = integer(fields[3].substr(0, dot));
            if (frame >= rates.nominal_frame) throw std::runtime_error("TTML frame out of range");
            result = add(result, decimal(fields[3].substr(0, dot), 1000000 * rates.frame_den, rates.frame_num));
            if (dot != text.npos) {
                const auto sub = fields[3].substr(dot + 1);
                if (integer(sub) >= rates.subframe) throw std::runtime_error("TTML subframe out of range");
                result = add(result, decimal(sub, 1000000 * rates.frame_den, rates.frame_num * rates.subframe));
            }
        }
        return result;
    }
    for (const auto unit : {"ms", "h", "m", "s", "f", "t"}) {
        if (!text.ends_with(unit)) continue;
        const auto number = text.substr(0, text.size() - std::char_traits<char>::length(unit));
        if (std::string_view(unit) == "ms") return decimal(number, 1000);
        if (std::string_view(unit) == "h") return decimal(number, 3600000000LL);
        if (std::string_view(unit) == "m") return decimal(number, 60000000);
        if (std::string_view(unit) == "s") return decimal(number, 1000000);
        if (std::string_view(unit) == "f") return decimal(number, 1000000 * rates.frame_den, rates.frame_num);
        return decimal(number, 1000000 * rates.tick_den, rates.tick_num);
    }
    throw std::runtime_error("Unsupported TTML time expression: " + std::string(text));
}
struct Piece { Time begin, end; int paragraph; bool preserve; std::string text; const XMLElement* owner; };
struct BodyContent {
    std::vector<Piece> pieces;
    int paragraphs = 0;
    std::optional<Time> empty_begin;
};
void record_timed_begin(std::optional<Time>& earliest, const XMLElement* owner, Time begin) {
    for (auto* e = owner; e; e = e->Parent()->ToElement()) {
        if (e->Attribute("begin") || e->Attribute("end") || e->Attribute("dur")) {
            earliest = std::min(earliest.value_or(begin), begin);
            return;
        }
    }
}
void walk(const XMLElement* e, Time parent_begin, Time parent_end, int paragraph, bool preserve,
          const Rates& rates, BodyContent& content, int depth = 0) {
    if (depth > 64) throw std::runtime_error("TTML nesting exceeds 64 levels");
    if (uri(e, e->Name()) != tt_ns) throw std::runtime_error("Unsupported element inside TTML body");
    const auto name = local(e->Name());
    if (name != "body" && name != "div" && name != "p" && name != "span" && name != "br")
        throw std::runtime_error("Unsupported TTML content element: " + std::string(name));
    if (const char* container = e->Attribute("timeContainer"); container && std::string_view(container) != "par")
        throw std::runtime_error("TTML timeContainer other than par is not implemented");
    Time begin = parent_begin, end = parent_end;
    if (const char* s = e->Attribute("begin")) begin = add(parent_begin, parse_time(s, rates));
    if (const char* s = e->Attribute("end")) end = std::min(end, add(parent_begin, parse_time(s, rates)));
    if (const char* s = e->Attribute("dur")) end = std::min(end, add(begin, parse_time(s, rates)));
    if (begin >= end) return;
    if (const char* space = attribute(e, "space", xml_ns)) {
        if (std::string_view(space) != "preserve" && std::string_view(space) != "default")
            throw std::runtime_error("Invalid xml:space");
        preserve = std::string_view(space) == "preserve";
    }
    if (name == "p") paragraph = ++content.paragraphs;
    if (name == "br") {
        if (paragraph >= 0) content.pieces.push_back({begin, end, paragraph, true, "\n", e});
        return;
    }
    // An empty paragraph or span can carry a clear time without contributing any text or layout.
    if (paragraph >= 0 && !e->FirstChildElement() && !e->GetText())
        record_timed_begin(content.empty_begin, e, begin);
    for (const auto* node = e->FirstChild(); node; node = node->NextSibling()) {
        if (const auto* child = node->ToElement()) walk(child, begin, end, paragraph, preserve, rates, content, depth + 1);
        else if (const auto* text = node->ToText(); text && paragraph >= 0)
            content.pieces.push_back({begin, end, paragraph, preserve, text->Value(), e});
    }
}
bool ascii_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
std::string piece_text(const Piece& piece, char previous) {
    if (piece.preserve) return piece.text;
    std::string text;
    for (char c : piece.text) {
        if (ascii_space(c)) {
            if (previous == ' ' || previous == '\n') continue;
            c = ' ';
        }
        text += c;
        previous = c;
    }
    return text;
}
std::string text_at(const std::vector<Piece>& pieces, Time time) {
    std::string result;
    int paragraph = -1;
    bool trailing_preserved = false;
    auto trim = [&] { if (!trailing_preserved) while (!result.empty() && result.back() == ' ') result.pop_back(); };
    for (const auto& piece : pieces) {
        if (piece.begin > time || piece.end <= time) continue;
        const bool new_paragraph = paragraph != piece.paragraph;
        const auto text = piece_text(piece, new_paragraph || result.empty() ? '\n' : result.back());
        if (text.empty()) continue;
        if (new_paragraph) {
            trim();
            if (paragraph >= 0 && !result.empty()) result += '\n';
            paragraph = piece.paragraph;
        }
        if (local(piece.owner->Name()) == "br") trim();
        result += text;
        trailing_preserved = piece.preserve;
    }
    trim();
    return result;
}
constexpr std::string_view styling_ns = "http://www.w3.org/ns/ttml#styling";
using Properties = std::map<std::string, std::string>;
std::vector<std::string> words(const std::string& s) {
    std::istringstream stream(s); stream.imbue(std::locale::classic());
    std::vector<std::string> result;
    for (std::string word; stream >> word;) result.push_back(word);
    return result;
}
double real_number(std::string_view s) {
    double n = 0;
#ifdef TS_TOOLS_USE_STRTOD_L
    // strtod_l also accepts leading whitespace, a leading '+', and hexadecimal numbers.
    bool valid = !s.empty() && s.front() != '+' && s.find_first_not_of("0123456789-+.eE") == s.npos;
    if (valid) {
        const std::string text(s); // The view can end just before a TTML unit such as "px".
        locale_t loc = newlocale(LC_ALL_MASK, "C", nullptr);
        if (!loc) throw std::runtime_error("Cannot create C locale for TTML layout");
        char* end = nullptr;
        errno = 0;
        n = strtod_l(text.c_str(), &end, loc);
        valid = end == text.c_str() + text.size() && !(errno == ERANGE && n == 0);
        freelocale(loc);
    }
#else
    const auto r = std::from_chars(s.data(), s.data() + s.size(), n);
    const bool valid = r.ec == std::errc{} && r.ptr == s.data() + s.size();
#endif
    if (!valid || !std::isfinite(n))
        throw std::runtime_error("Invalid TTML layout number: " + std::string(s));
    return n;
}
uint32_t text_color(std::string s) {
    static const std::map<std::string, uint32_t> names{
        {"white",0xffffffff}, {"black",0x000000ff}, {"red",0xff0000ff}, {"green",0x008000ff},
        {"lime",0x00ff00ff}, {"blue",0x0000ffff}, {"yellow",0xffff00ff}, {"cyan",0x00ffffff},
        {"aqua",0x00ffffff}, {"magenta",0xff00ffff}, {"fuchsia",0xff00ffff}, {"transparent",0},
        {"silver",0xc0c0c0ff}, {"gray",0x808080ff}, {"maroon",0x800000ff}, {"olive",0x808000ff},
        {"purple",0x800080ff}, {"teal",0x008080ff}, {"navy",0x000080ff}};
    if (auto it = names.find(s); it != names.end()) return it->second;
    if (s.size() == 7 || s.size() == 9) {
        uint32_t value = 0;
        const auto r = std::from_chars(s.data() + 1, s.data() + s.size(), value, 16);
        if (s[0] == '#' && r.ec == std::errc{} && r.ptr == s.data() + s.size())
            return s.size() == 7 ? (value << 8) | 255 : value;
    }
    throw std::runtime_error("Unsupported TTML colour: " + s);
}
struct Layout {
    TextStyle style;
    bool positioned = false;
    double x = 0, y = 0, width = 1920, height = 1080, line_height = 60;
    bool auto_line_height = true;
    int horizontal = 0, vertical = 0; // left/centre/right, top/centre/bottom
    const tinyxml2::XMLElement* anchor = nullptr;
    const tinyxml2::XMLElement* region = nullptr;
};
class TtmlStyles {
    using Element = tinyxml2::XMLElement;
    std::map<std::string, const Element*> ids_;
    std::map<const Element*, Layout> cache_;
    double canvas_w_ = 1920, canvas_h_ = 1080, cells_x_ = 32, cells_y_ = 15;
    void collect(const Element* e) {
        if (const char* id = attribute(e, "id", xml_ns)) ids_[id] = e;
        for (auto* c = e->FirstChildElement(); c; c = c->NextSiblingElement()) collect(c);
    }
    Properties declared(const Element* e, int depth = 0) const {
        if (depth > 32) throw std::runtime_error("Cyclic or excessively deep TTML style references");
        Properties p;
        if (const char* refs = e->Attribute("style"))
            for (const auto& id : words(refs)) {
                const auto it = ids_.find(id);
                if (it == ids_.end()) throw std::runtime_error("Unknown TTML style: " + id);
                for (const auto& [k,v] : declared(it->second, depth + 1)) p[k] = v;
            }
        for (const auto* a = e->FirstAttribute(); a; a = a->Next()) {
            const auto ns = uri(e, a->Name(), true), name = local(a->Name());
            if (ns == styling_ns || (ns == "http://www.arib.or.jp/ns/arib-ttml/v1_0" && name == "letter-spacing"))
                p[std::string(name)] = a->Value();
        }
        return p;
    }
    double length(std::string_view s, bool horizontal, double percent, double em) const {
        const double pixels = horizontal ? canvas_w_ : canvas_h_;
        const double output = horizontal ? 1920 : 1080;
        if (s.ends_with("px")) return real_number(s.substr(0, s.size()-2)) * output / pixels;
        if (s.ends_with('%')) return real_number(s.substr(0, s.size()-1)) * percent / 100;
        if (s.ends_with("em")) return real_number(s.substr(0, s.size()-2)) * em;
        if (s.ends_with('c')) return real_number(s.substr(0, s.size()-1)) * output / (horizontal ? cells_x_ : cells_y_);
        throw std::runtime_error("Unsupported TTML layout length: " + std::string(s));
    }
    void apply(Layout& l, const Properties& p, const Element* owner) const {
        auto get = [&](const char* key) -> const std::string* {
            const auto it = p.find(key); return it == p.end() ? nullptr : &it->second;
        };
        if (const auto* s = get("writingMode"); s && *s != "lrtb" && *s != "lr")
            throw std::runtime_error("Formatting currently supports horizontal left-to-right TTML only");
        if (const auto* s = get("fontSize")) {
            const auto w = words(*s);
            if (w.empty() || w.size() > 2) throw std::runtime_error("Invalid TTML fontSize");
            const bool region = local(owner->Name()) == "region";
            const double old_h = region ? 1080 / cells_y_ : l.style.size;
            const double old_w = region ? 1920 / cells_x_ : l.style.size * l.style.scale_x / 100;
            const double fh = length(w.back(), false, old_h, old_h);
            // A single length specifies a square in source coordinates, even for non-square cells.
            const double fw = w.size() == 1 ? fh * (1920 / canvas_w_) / (1080 / canvas_h_) :
                                              length(w.front(), true, old_w, old_w);
            if (fw <= 0 || fh <= 0) throw std::runtime_error("Non-positive TTML fontSize");
            l.style.size = fh; l.style.scale_x = fw / fh * 100;
            if (l.auto_line_height) l.line_height = fh * 1.2;
        }
        const double em_width = l.style.size * l.style.scale_x / 100;
        if (const auto* s = get("origin"); s && *s != "auto") {
            const auto w = words(*s);
            if (w.size() != 2) throw std::runtime_error("Invalid TTML origin");
            l.x = length(w[0], true, 1920, em_width); l.y = length(w[1], false, 1080, l.style.size);
            l.positioned = true; l.anchor = owner;
        }
        if (const auto* s = get("extent"); s && *s != "auto") {
            const auto w = words(*s);
            if (w.size() != 2) throw std::runtime_error("Invalid TTML extent");
            l.width = length(w[0], true, 1920, em_width); l.height = length(w[1], false, 1080, l.style.size);
        }
        if (const auto* s = get("lineHeight")) {
            l.auto_line_height = *s == "normal";
            l.line_height = l.auto_line_height ? l.style.size * 1.2 : length(*s, false, l.style.size, l.style.size);
        }
        if (const auto* s = get("letter-spacing")) l.style.spacing = length(*s, true, em_width, em_width);
        if (const auto* s = get("color")) l.style.rgba = text_color(*s);
        if (const auto* s = get("fontWeight")) l.style.bold = *s == "bold";
        if (const auto* s = get("fontStyle")) l.style.italic = *s == "italic" || *s == "oblique";
        if (const auto* s = get("textDecoration")) {
            for (const auto& word : words(*s)) {
                if (word == "underline") l.style.underline = true;
                else if (word == "noUnderline" || word == "none") l.style.underline = false;
            }
        }
        if (const auto* s = get("textAlign")) l.horizontal = *s == "center" ? 1 : (*s == "right" || *s == "end" ? 2 : 0);
        if (const auto* s = get("displayAlign")) l.vertical = *s == "center" ? 1 : (*s == "after" ? 2 : 0);
    }
    void inherit_content(Layout& layout, const Element* e) const {
        if (!e || local(e->Name()) == "tt") return; // Content inheritance starts at body.
        inherit_content(layout, e->Parent()->ToElement());
        auto props = declared(e);
        props.erase("origin"); props.erase("extent"); props.erase("displayAlign"); props.erase("writingMode");
        apply(layout, props, e);
    }
public:
    explicit TtmlStyles(const Element* root) {
        collect(root);
        // B62 recordings in this tool use the UHD coordinate plane when extent is omitted.
        for (auto* a = root->FirstAttribute(); a; a = a->Next())
            if (std::string_view(a->Name()).starts_with("xmlns") && std::string_view(a->Value()) == "http://www.arib.or.jp/ns/arib-ttml/v1_0") {
                canvas_w_ = 3840; canvas_h_ = 2160;
            }
        if (const char* s = attribute(root, "extent", styling_ns)) {
            const auto w = words(s);
            if (w.size() != 2 || !w[0].ends_with("px") || !w[1].ends_with("px")) throw std::runtime_error("TTML root extent must be in pixels");
            canvas_w_ = real_number(std::string_view(w[0]).substr(0,w[0].size()-2));
            canvas_h_ = real_number(std::string_view(w[1]).substr(0,w[1].size()-2));
        }
        if (const char* s = attribute(root, "cellResolution", parameter_ns)) {
            const auto w = words(s);
            if (w.size() != 2) throw std::runtime_error("Invalid TTML cellResolution");
            cells_x_ = real_number(w[0]); cells_y_ = real_number(w[1]);
        }
        if (canvas_w_ <= 0 || canvas_h_ <= 0 || cells_x_ <= 0 || cells_y_ <= 0) throw std::runtime_error("Invalid TTML canvas dimensions");
    }
    Layout resolve(const Element* e) {
        if (const auto it = cache_.find(e); it != cache_.end()) return it->second;
        Layout result;
        const auto* parent = e->Parent()->ToElement();
        if (parent) result = resolve(parent);
        if (const char* region = e->Attribute("region")) {
            const auto it = ids_.find(region);
            if (it == ids_.end()) throw std::runtime_error("Unknown TTML region: " + std::string(region));
            if (result.region != it->second) {
                result = Layout{};
                result.region = result.anchor = it->second;
                result.positioned = true;
                apply(result, declared(it->second), it->second);
                inherit_content(result, parent);
            }
        }
        auto props = declared(e);
        if (local(e->Name()) == "tt") props.erase("extent"); // canvas size is not a region extent
        apply(result, props, e);
        return cache_[e] = result;
    }
};

std::vector<TextBlock> blocks_at(const std::vector<Piece>& pieces, Time time, TtmlStyles& styles) {
    std::vector<TextBlock> blocks;
    std::map<std::pair<const tinyxml2::XMLElement*, int>, size_t> indices;
    std::vector<Layout> layouts;
    std::vector<double> heights;
    std::vector<int> paragraphs;
    std::vector<bool> preserved;
    for (const auto& p : pieces) {
        if (p.begin > time || p.end <= time) continue;
        const auto layout = styles.resolve(p.owner);
        const auto key = std::make_pair(layout.anchor, layout.positioned ? p.paragraph : 0);
        auto found = indices.find(key);
        char previous = '\n';
        if (found != indices.end() && paragraphs[found->second] == p.paragraph) {
            const auto& runs = blocks[found->second].runs;
            if (!runs.empty()) previous = runs.back().text.back();
        }
        const auto text = piece_text(p, previous);
        if (text.empty()) continue;
        if (found == indices.end()) {
            indices[key] = blocks.size();
            blocks.push_back({layout.positioned, layout.x, layout.y, 7, {}});
            layouts.push_back(layout); heights.push_back(0); paragraphs.push_back(p.paragraph); preserved.push_back(false);
        }
        const auto index = indices.at(key);
        auto& block = blocks[index];
        auto trim = [&] {
            if (preserved[index]) return;
            while (!block.runs.empty()) {
                auto& text = block.runs.back().text;
                while (!text.empty() && text.back() == ' ') text.pop_back();
                if (!text.empty()) break;
                block.runs.pop_back();
            }
        };
        if (paragraphs[index] != p.paragraph) {
            trim(); append_run(block, "\n", layout.style); paragraphs[index] = p.paragraph;
        }
        if (local(p.owner->Name()) == "br") trim();
        append_run(block, text, layout.style);
        preserved[index] = p.preserve;
        layouts[index].line_height = std::max(layouts[index].line_height, layout.line_height);
        heights[index] = std::max(heights[index], layout.style.size);
    }
    std::map<const tinyxml2::XMLElement*, double> total_height, flowed;
    std::vector<double> block_heights;
    for (size_t i = 0; i < blocks.size(); ++i) {
        size_t lines = 1;
        for (const auto& run : blocks[i].runs) lines += std::count(run.text.begin(), run.text.end(), '\n');
        const double height = layouts[i].line_height * lines;
        block_heights.push_back(height);
        if (layouts[i].positioned) total_height[layouts[i].anchor] += height;
    }
    for (size_t i = 0; i < blocks.size(); ++i) {
        auto& block = blocks[i]; const auto& l = layouts[i];
        if (!preserved[i]) {
            while (!block.runs.empty()) {
                auto& text = block.runs.back().text;
                while (!text.empty() && text.back() == ' ') text.pop_back();
                if (!text.empty()) break;
                block.runs.pop_back();
            }
        }
        if (!l.positioned) continue;
        block.x += l.width * l.horizontal / 2;
        block.alignment = 7 + l.horizontal;
        block.y += (l.height - total_height[l.anchor]) * l.vertical / 2;
        block.y += std::max(0.0, (l.line_height - heights[i]) / 2) + flowed[l.anchor];
        flowed[l.anchor] += block_heights[i];
    }
    // ASS has no line-height tag. Give positioned explicit line breaks their own
    // positions instead of letting font metrics silently replace TTML lineHeight.
    std::vector<TextBlock> lines;
    for (size_t i = 0; i < blocks.size(); ++i) {
        const auto& block = blocks[i];
        if (!block.positioned) { lines.push_back(block); continue; }
        TextBlock line{true, block.x, block.y, block.alignment, {}};
        for (const auto& run : block.runs) {
            size_t from = 0;
            for (;;) {
                const auto end = run.text.find('\n', from);
                append_run(line, run.text.substr(from, end == std::string::npos ? end : end - from), run.style);
                if (end == std::string::npos) break;
                lines.push_back(line); line.runs.clear(); line.y += layouts[i].line_height;
                from = end + 1;
            }
        }
        lines.push_back(std::move(line));
    }
    return lines;
}
}



TtmlDocument parse_ttml(std::string_view xml, bool formatting) {
    // Keep inter-element text; TTML xml:space handling decides what to collapse.
    XMLDocument doc(true, PEDANTIC_WHITESPACE);
    const auto status = doc.Parse(xml.data(), xml.size());
    if (status != XML_SUCCESS) {
        if (status == XML_ELEMENT_DEPTH_EXCEEDED) throw std::runtime_error(doc.ErrorStr());
        throw UnreadableXml(doc.ErrorStr());
    }
    const auto* root = doc.RootElement();
    if (!root || root->NextSiblingElement()) throw UnreadableXml("Expected exactly one XML root element");
    if (local(root->Name()) != "tt") throw std::runtime_error("Expected a TTML tt root element");
    const auto ns = uri(root, root->Name());
    if (ns != tt_ns && !(ns.empty() && !root->FirstChildElement()))
        throw std::runtime_error("Unsupported TTML namespace");
    if (const char* base = attribute(root, "timeBase", parameter_ns); base && std::string_view(base) != "media")
        throw std::runtime_error("Only TTML media time base is implemented");
    Rates rates;
    if (const char* value = attribute(root, "frameRate", parameter_ns)) rates.nominal_frame = rates.frame_num = integer(value);
    if (const char* value = attribute(root, "subFrameRate", parameter_ns)) rates.subframe = integer(value);
    if (const char* value = attribute(root, "frameRateMultiplier", parameter_ns)) {
        const std::string_view s(value);
        const auto pos = s.find(' ');
        if (pos == s.npos) throw std::runtime_error("Invalid frameRateMultiplier");
        const auto num = integer(s.substr(0, pos));
        rates.frame_den = integer(s.substr(pos + 1));
        if (num > 1000000 || rates.frame_num > 1000000) throw std::runtime_error("TTML frame rate too large");
        rates.frame_num *= num;
    }
    if (!rates.frame_num || !rates.frame_den || !rates.subframe || rates.frame_num > 1000000000 ||
        rates.frame_den > 1000000 || rates.subframe > 1000000 || rates.frame_num > infinity / rates.subframe)
        throw std::runtime_error("Invalid TTML frame rate parameters");
    if (const char* value = attribute(root, "tickRate", parameter_ns)) rates.tick_num = integer(value);
    else if (attribute(root, "frameRate", parameter_ns)) {
        rates.tick_num = rates.frame_num * rates.subframe; rates.tick_den = rates.frame_den;
    }
    if (!rates.tick_num || rates.tick_num > 1000000000) throw std::runtime_error("Invalid TTML tick rate");
    BodyContent content;
    bool preserve = false;
    if (const char* space = attribute(root, "space", xml_ns)) preserve = std::string_view(space) == "preserve";
    for (const auto* e = root->FirstChildElement(); e; e = e->NextSiblingElement()) {
        if (local(e->Name()) == "body" && uri(e, e->Name()) == tt_ns)
            walk(e, 0, infinity, -1, preserve, rates, content);
    }
    const auto& pieces = content.pieces;
    if (pieces.size() > 10000) throw std::runtime_error("TTML document has too many text pieces");
    std::set<Time> boundaries;
    for (const auto& piece : pieces) { boundaries.insert(piece.begin); boundaries.insert(piece.end); }
    TtmlDocument result;
    std::optional<TtmlStyles> styles;
    if (formatting) styles.emplace(root);
    for (auto it = boundaries.begin(); it != boundaries.end() && *it != infinity; ++it) {
        const auto next = std::next(it);
        const auto text = text_at(pieces, *it);
        // A whitespace-only interval has no caption to anchor to packet time.
        if (std::all_of(text.begin(), text.end(), ascii_space)) continue;
        const std::optional<Time> end = next == boundaries.end() || *next == infinity ? std::nullopt : std::optional<Time>(*next);
        auto blocks = styles ? blocks_at(pieces, *it, *styles) : std::vector<TextBlock>{};
        if (!result.cues.empty() && result.cues.back().end == *it && result.cues.back().text == text && result.cues.back().blocks == blocks)
            result.cues.back().end = end;
        else result.cues.push_back({*it, end, text, std::move(blocks)});
    }
    if (result.cues.empty()) {
        result.clear_time = content.empty_begin;
        for (const auto& piece : pieces) record_timed_begin(result.clear_time, piece.owner, piece.begin);
    }
    return result;
}
} // namespace ts_tools
