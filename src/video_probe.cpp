#include "video_probe.hpp"
#include "bit_reader.hpp"
#include <algorithm>
#include <bit>
#include <numeric>

namespace ts_tools {
namespace {
constexpr size_t max_probe_nal = 64 * 1024;
constexpr const char* invalid = "Invalid video sequence parameter set";

std::string_view primaries_name(unsigned v) {
    switch (v) {
    case 1: return "bt709";
    case 5: return "bt470bg";
    case 6: return "smpte170m";
    case 9: return "bt2020";
    case 12: return "smpte432";
    default: return {};
    }
}
std::string_view transfer_name(unsigned v) {
    switch (v) {
    case 1: return "bt709";
    case 6: return "smpte170m";
    case 14: return "bt2020-10";
    case 15: return "bt2020-12";
    case 16: return "smpte2084";
    case 18: return "arib-std-b67";
    default: return {};
    }
}
std::string_view matrix_name(unsigned v) {
    switch (v) {
    case 0: return "rgb";
    case 1: return "bt709";
    case 5: return "bt470bg";
    case 6: return "smpte170m";
    case 9: return "bt2020nc";
    case 10: return "bt2020c";
    default: return {};
    }
}
std::string color_token(unsigned v, std::string_view name) {
    return name.empty() ? std::to_string(v) : std::string(name);
}

struct ColorInfo {
    bool present = false;
    unsigned primaries = 2, transfer = 2, matrix = 2;
    std::string describe() const {
        if (!present) return {};
        auto text = color_token(primaries, primaries_name(primaries)) + "/" +
                    color_token(transfer, transfer_name(transfer)) + "/" +
                    color_token(matrix, matrix_name(matrix));
        if (transfer == 18) text += " (HLG)";
        else if (transfer == 16) text += " (PQ)";
        return text;
    }
};

struct Picture {
    unsigned width, height;
    uint64_t scale = 0, interval = 0;
    bool per_field = false, picture_timing = false;
    ColorInfo color{};
    void crop(Bits& b, unsigned chroma, unsigned field_factor) {
        if (!b.get(1)) return;
        const uint64_t left = b.ue(), right = b.ue(), top = b.ue(), bottom = b.ue();
        const auto x = (left + right) * (chroma == 1 || chroma == 2 ? 2 : 1);
        const auto y = (top + bottom) * (chroma == 1 ? 2 : 1) * field_factor;
        if (x >= width || y >= height) throw std::runtime_error(invalid);
        width -= unsigned(x);
        height -= unsigned(y);
    }
    std::string describe() const {
        auto text = std::to_string(width) + "x" + std::to_string(height);
        if (per_field) text += " per field";
        if (!scale || !interval) text += ", frame rate unknown";
        else {
            const auto divisor = std::gcd(scale, interval);
            text += ", " + std::to_string(scale / divisor);
            if (interval != divisor) text += "/" + std::to_string(interval / divisor);
            text += " fps";
        }
        if (auto c = color.describe(); !c.empty()) text += ", " + c;
        return text;
    }
};

void vui_signal(Bits& b, ColorInfo& color) {
    if (b.get(1) && b.get(8) == 255) b.skip(32); // extended SAR
    if (b.get(1)) b.skip(1); // overscan
    if (b.get(1)) {
        b.skip(4);
        if (b.get(1)) {
            color.present = true;
            color.primaries = b.get(8);
            color.transfer = b.get(8);
            color.matrix = b.get(8);
        }
    }
    if (b.get(1)) { b.ue(); b.ue(); } // chroma sample locations
}

void avc_scaling_lists(Bits& b, unsigned chroma) {
    for (unsigned i = 0; i < (chroma == 3 ? 12u : 8u); ++i) {
        if (!b.get(1)) continue;
        int scale = 8;
        for (unsigned j = 0; scale && j < (i < 6 ? 16u : 64u); ++j) {
            const auto code = b.ue(256);
            const int delta = code & 1 ? int(code + 1) / 2 : -int(code) / 2;
            scale = (scale + delta + 256) % 256;
        }
    }
}

void avc_hrd(Bits& b) {
    const unsigned count = b.ue(31) + 1;
    b.skip(8); // bit rate and CPB size scales
    for (unsigned i = 0; i < count; ++i) { b.ue(); b.ue(); b.skip(1); }
    b.skip(20); // delay and time offset lengths
}

Picture avc_picture(Bits& b) {
    const auto profile = b.get(8);
    b.skip(16); // constraints and level
    b.ue(31); // SPS id
    unsigned chroma = 1;
    switch (profile) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86:
    case 118: case 128: case 138: case 139: case 134: case 135: case 144: {
        chroma = b.ue(3);
        const bool separate_planes = chroma == 3 && b.get(1);
        b.ue(6); b.ue(6); b.skip(1); // bit depths and transform bypass
        if (b.get(1)) avc_scaling_lists(b, chroma);
        if (separate_planes) chroma = 0;
        break;
    }
    case 66: case 77: case 88: break;
    default: throw std::runtime_error(invalid);
    }
    b.ue(12); // log2_max_frame_num_minus4
    const auto poc_type = b.ue(2);
    if (!poc_type) b.ue(12);
    if (poc_type == 1) {
        b.skip(1); b.ue(); b.ue();
        const auto cycle = b.ue(255);
        for (unsigned i = 0; i < cycle; ++i) b.ue();
    }
    b.ue(); b.skip(1);
    const auto width = (b.ue(65535) + 1) * 16;
    const auto map_height = (b.ue(65535) + 1) * 16;
    const unsigned field_factor = 2 - b.get(1);
    if (field_factor == 2) b.skip(1);
    b.skip(1); // direct_8x8_inference_flag
    Picture picture{width, map_height * field_factor};
    picture.crop(b, chroma, field_factor);
    if (!b.get(1)) return picture;
    vui_signal(b, picture.color);
    if (!b.get(1)) return picture;
    const uint64_t tick = b.get(32), scale = b.get(32);
    if (!b.get(1)) return picture; // timing clock without a fixed cadence
    const bool nal_hrd = b.get(1);
    if (nal_hrd) avc_hrd(b);
    const bool vcl_hrd = b.get(1);
    if (vcl_hrd) avc_hrd(b);
    if (nal_hrd || vcl_hrd) b.skip(1);
    if (!b.get(1)) { // With pic_struct SEI, repeated fields can change the picture duration.
        picture.scale = scale;
        picture.interval = 2 * tick;
    }
    return picture;
}

void hevc_profile(Bits& b, unsigned layers_minus1) {
    b.skip(96); // general profile, compatibility, constraints and level
    std::array<unsigned, 7> flags{};
    for (unsigned i = 0; i < layers_minus1; ++i) flags[i] = b.get(2);
    if (layers_minus1) b.skip(2 * (8 - layers_minus1));
    for (unsigned i = 0; i < layers_minus1; ++i) {
        if (flags[i] & 2) b.skip(88);
        if (flags[i] & 1) b.skip(8);
    }
}

void hevc_scaling_lists(Bits& b) {
    for (unsigned size = 0; size < 4; ++size) {
        for (unsigned id = 0; id < 6; id += size == 3 ? 3 : 1) {
            if (!b.get(1)) { b.ue(); continue; }
            if (size > 1) b.ue(); // DC coefficient
            for (unsigned i = 0; i < (size ? 64u : 16u); ++i) b.ue();
        }
    }
}

void hevc_reference_sets(Bits& b) {
    const auto count = b.ue(64);
    std::vector<int64_t> refs;
    for (unsigned i = 0; i < count; ++i) {
        if (i && b.get(1)) {
            const bool negative = b.get(1);
            const int64_t step = int64_t(b.ue(32767) + 1) * (negative ? -1 : 1);
            refs.push_back(0);
            std::vector<int64_t> next;
            for (auto ref : refs) {
                const bool use = b.get(1) || b.get(1); // used_by_curr_pic or use_delta
                if (use && ref + step) next.push_back(ref + step);
            }
            // Next prediction indexes negative POCs nearest first, then positive POCs nearest first.
            std::sort(next.begin(), next.end(), [](int64_t a, int64_t c) {
                if (a < 0 && c < 0) return a > c;
                return a < c;
            });
            refs = std::move(next);
        } else {
            const unsigned negatives = b.ue(16), positives = b.ue(16);
            refs.clear();
            for (const bool negative : {true, false}) {
                int64_t poc = 0;
                for (unsigned j = 0; j < (negative ? negatives : positives); ++j) {
                    poc += int64_t(b.ue(32767) + 1) * (negative ? -1 : 1);
                    refs.push_back(poc);
                    b.skip(1);
                }
            }
        }
        if (refs.size() > 16) throw std::runtime_error(invalid);
    }
}

uint64_t hevc_hrd_interval(Bits& b, unsigned layers_minus1) {
    const bool nal = b.get(1), vcl = b.get(1);
    bool sub_pic = false;
    if (nal || vcl) {
        sub_pic = b.get(1);
        if (sub_pic) b.skip(19);
        b.skip(8 + (sub_pic ? 4 : 0) + 15);
    }
    uint64_t interval = 0;
    for (unsigned i = 0; i <= layers_minus1; ++i) {
        const bool fixed = b.get(1) || b.get(1); // fixed_pic_rate_general or fixed within CVS
        interval = fixed ? uint64_t(b.ue(2047)) + 1 : 0;
        const bool low_delay = !fixed && b.get(1);
        const auto cpbs = low_delay ? 1 : b.ue(31) + 1;
        for (bool present : {nal, vcl}) {
            if (!present) continue;
            for (unsigned j = 0; j < cpbs; ++j) {
                b.ue(); b.ue();
                if (sub_pic) { b.ue(); b.ue(); }
                b.skip(1);
            }
        }
    }
    return interval; // Cadence of the full stream, including the highest temporal sublayer.
}

Picture hevc_picture(Bits& b) {
    b.skip(4); // VPS id
    const unsigned layers_minus1 = b.get(3);
    if (layers_minus1 > 6) throw std::runtime_error(invalid);
    b.skip(1);
    hevc_profile(b, layers_minus1);
    b.ue(15);
    unsigned chroma = b.ue(3);
    if (chroma == 3 && b.get(1)) chroma = 0;
    Picture picture{b.ue(65535), b.ue(65535)};
    if (!picture.width || !picture.height) throw std::runtime_error(invalid);
    picture.crop(b, chroma, 1);
    b.ue(8); b.ue(8);
    const auto poc_bits = b.ue(12) + 4;
    const unsigned first_layer = b.get(1) ? 0 : layers_minus1;
    for (unsigned i = first_layer; i <= layers_minus1; ++i) { b.ue(); b.ue(); b.ue(); }
    for (unsigned i = 0; i < 6; ++i) b.ue(); // coding and transform block sizes/hierarchy
    if (b.get(1) && b.get(1)) hevc_scaling_lists(b);
    b.skip(2); // AMP and SAO flags
    if (b.get(1)) { b.skip(8); b.ue(); b.ue(); b.skip(1); } // PCM parameters
    hevc_reference_sets(b);
    if (b.get(1)) {
        const auto long_term = b.ue(32);
        b.skip(long_term * (poc_bits + 1));
    }
    b.skip(2);
    if (!b.get(1)) return picture;
    vui_signal(b, picture.color);
    b.skip(1); // neutral_chroma_indication_flag
    picture.per_field = b.get(1);
    picture.picture_timing = b.get(1); // frame_field_info_present_flag
    if (b.get(1)) { b.ue(); b.ue(); b.ue(); b.ue(); } // default display window
    if (!b.get(1)) return picture;
    const uint64_t tick = b.get(32), scale = b.get(32);
    if (b.get(1)) b.ue(); // POC tick distance alone does not establish display cadence.
    if (b.get(1) && !picture.per_field) {
        picture.interval = tick * hevc_hrd_interval(b, layers_minus1);
        picture.scale = scale;
    }
    return picture;
}

std::vector<uint8_t> unescape(Bytes payload) {
    std::vector<uint8_t> rbsp;
    unsigned zeros = 0;
    for (size_t i = 0; i < payload.size(); ++i) {
        const auto byte = payload[i];
        if (zeros == 2 && byte <= 3) {
            if (byte != 3 || i + 1 >= payload.size() || payload[i + 1] > 3) return {};
            zeros = 0;
            continue;
        }
        rbsp.push_back(byte);
        zeros = byte == 0 ? zeros + 1 : 0;
    }
    return rbsp;
}

std::string format_alt_transfer(unsigned v) {
    auto text = ", alt transfer " + color_token(v, transfer_name(v));
    if (v == 18) text += " (HLG, SEI)";
    else if (v == 16) text += " (PQ, SEI)";
    else text += " (SEI)";
    return text;
}

struct HevcSeiInfo {
    std::optional<unsigned> pic_struct;
    std::optional<unsigned> alt_transfer;
};

HevcSeiInfo hevc_prefix_sei(Bytes rbsp) {
    HevcSeiInfo info;
    if (rbsp.empty() || rbsp.back() != 0x80) return info;
    rbsp = rbsp.first(rbsp.size() - 1); // SEI messages are byte-aligned.
    auto number = [&](unsigned& value) {
        while (!rbsp.empty()) {
            const auto byte = rbsp.front();
            rbsp = rbsp.subspan(1);
            value += byte;
            if (byte != 255) return true;
        }
        return false;
    };
    while (!rbsp.empty()) {
        unsigned type = 0, size = 0;
        if (!number(type) || !number(size) || size > rbsp.size()) return info;
        if (type == 1 && size && !info.pic_struct) info.pic_struct = rbsp.front() >> 4; // picture timing SEI
        else if (type == 147 && size && !info.alt_transfer) info.alt_transfer = rbsp.front(); // alternative transfer characteristics SEI
        rbsp = rbsp.subspan(size);
    }
    return info;
}
}

std::string VideoProbe::result() const {
    auto text = (pic_struct_ && *pic_struct_ == 0 && !ordinary_frame_.empty()) ? ordinary_frame_ : dimensions_;
    if (text.empty()) return {};
    if (alt_transfer_) text += format_alt_transfer(*alt_transfer_);
    return text;
}

bool VideoProbe::is_sps(uint8_t header) const {
    if (hevc_) return header == (33 << 1); // base-layer SPS
    return !(header & 0x80) && (header & 0x60) && (header & 31) == 7;
}

bool VideoProbe::is_prefix_sei(uint8_t header) const {
    return hevc_ && !dimensions_.empty() && header == (39 << 1);
}

bool VideoProbe::ends_timing_search(uint8_t header) const {
    const auto type = header >> 1;
    return hevc_ && !dimensions_.empty() && (type < 34 || (type >= 35 && type <= 37));
}

std::string VideoProbe::parse(Bytes nal) {
    const size_t header = hevc_ ? 2 : 1;
    if (nal.size() <= header || nal.size() > max_probe_nal) return {};
    if (is_prefix_sei(nal[0])) {
        if ((nal[1] & 0xf8) || !(nal[1] & 7)) return {};
        const auto sei = hevc_prefix_sei(unescape(nal.subspan(2)));
        if (sei.pic_struct && !pic_struct_) pic_struct_ = sei.pic_struct;
        if (sei.alt_transfer && !alt_transfer_) alt_transfer_ = sei.alt_transfer;
        return {}; // Wait for the first slice so separate prefix SEIs (e.g. type 147) are included.
    }
    if (!is_sps(nal[0]) || (hevc_ && nal[1] != 1)) return {};
    auto rbsp = unescape(nal.subspan(header));
    if (rbsp.empty() || !rbsp.back()) return {};
    try {
        Bits bits(rbsp, invalid);
        bits.discard_trailing_bits(1 + std::countr_zero(rbsp.back()));
        auto picture = hevc_ ? hevc_picture(bits) : avc_picture(bits);
        if (hevc_) {
            if (picture.picture_timing && picture.scale && picture.interval) {
                // H.265 Table E.7: repeated fields or pictures span multiple HRD intervals.
                ordinary_frame_ = picture.describe() + " (first picture)";
                picture.interval = 0;
            }
            dimensions_ = picture.describe();
            return {};
        }
        return picture.describe();
    } catch (const std::runtime_error&) {
        return {}; // Try the next SPS after a cut or damaged header.
    }
}

std::string VideoProbe::read(Bytes unit) {
    if (length_prefixed_) {
        while (unit.size() >= 4) {
            const size_t n = uint32_t(unit[0]) << 24 | uint32_t(unit[1]) << 16 |
                             uint32_t(unit[2]) << 8 | unit[3];
            if (!n || n > unit.size() - 4) break;
            unit = unit.subspan(4);
            if (ends_timing_search(unit.front())) return result();
            if (is_sps(unit.front()) || is_prefix_sei(unit.front())) {
                auto info = parse(unit.first(n));
                if (!info.empty()) return info;
            }
            unit = unit.subspan(n);
        }
        if (!unit.empty()) {
            reset(); // A malformed MFU may hide an access-unit boundary.
            return result();
        }
        return {};
    }
    // Annex B start codes and the SPS itself may both straddle PES boundaries.
    for (const auto byte : unit) {
        if (header_next_ && ends_timing_search(byte)) return result();
        if (byte == 0) { zeros_ = std::min(zeros_ + 1, 3u); continue; }
        if (byte == 1 && zeros_ >= 2) {
            auto info = parse(nal_);
            nal_.clear();
            header_next_ = true;
            if (!info.empty()) return info;
        } else if (header_next_) {
            if (!zeros_ && (is_sps(byte) || is_prefix_sei(byte))) nal_.push_back(byte);
            header_next_ = false;
        } else if (!nal_.empty()) {
            if (nal_.size() + zeros_ + 1 > max_probe_nal) nal_.clear();
            else {
                nal_.insert(nal_.end(), zeros_, 0);
                nal_.push_back(byte);
            }
        }
        zeros_ = 0;
    }
    return {};
}

void VideoProbe::reset() {
    ordinary_frame_.clear();
    pic_struct_.reset();
    alt_transfer_.reset();
    nal_.clear();
    header_next_ = false;
    zeros_ = 0;
}

std::string VideoProbe::finish(bool nal_complete) {
    auto info = nal_complete ? parse(nal_) : std::string{};
    return info.empty() ? result() : info;
}
}
