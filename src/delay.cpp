#include "delay.hpp"
#include "cli_io.hpp"
#include <algorithm>
#include <iostream>

namespace ts_tools {
namespace {
struct Anchor {
    Time pts;
    uint64_t offset;
    unsigned segment;
};

struct VideoStart {
    bool configuration = false, finished = false;
    bool vps = false, sps = false, pps = false;
    bool multiple_sublayers = false;
    std::vector<uint8_t> tail;
    std::optional<Anchor> first;
    std::string reason;
    void observe(uint8_t codec, Bytes b, const PacketTime& time) {
        auto boundary = tail;
        boundary.insert(boundary.end(), b.begin(), b.begin() + std::min<size_t>(5, b.size()));
        for (size_t i = 0; i < tail.size() && i + 5 < boundary.size(); ++i) {
            if (boundary[i] || boundary[i+1] || boundary[i+2] != 1) continue;
            const unsigned code = boundary[i+3], nal = (code >> 1) & 63;
            if (codec == 2 ? (code == 0 || code == 0xb3) : nal <= 34) {
                reason = "Video picture or configuration header crosses a PES boundary"; return;
            }
        }
        if (b.size() < 5) tail = std::move(boundary);
        else tail.assign(b.end() - 5, b.end());
        if (tail.size() > 5) tail.erase(tail.begin(), tail.end() - 5);
        bool picture = false;
        for (size_t i = 0; i + 5 < b.size(); ++i) {
            if (b[i] || b[i+1] || b[i+2] != 1) continue;
            const unsigned code = b[i+3];
            bool access = false, leading = false;
            if (codec == 2) {
                if (code == 0xb3) configuration = true;
                if (code != 0) continue;
                const unsigned type = (b[i+5] >> 3) & 7;
                access = type == 1;
                leading = type == 3;
            } else {
                const unsigned nal = (code >> 1) & 63;
                if (nal == 32) vps = true;
                if (nal == 33) {
                    // sps_max_sub_layers_minus1 is in the first SPS payload byte.
                    if (b[i+5] & 0x0e) multiple_sublayers = true;
                    sps = true;
                }
                if (nal == 34) pps = true;
                configuration = vps && sps && pps;
                if (nal >= 32 || !(b[i+5] & 0x80)) continue; // first slice in picture
                access = nal >= 16 && nal <= 21;
                leading = nal >= 6 && nal <= 9;
            }
            if (picture && (first || (configuration && access))) {
                reason = "Multiple pictures share a PES timestamp"; return;
            }
            picture = true;
            if (!first && !(configuration && access)) continue;
            if (first && !leading) { finished = true; return; }
            if (!time.pts) { reason = "Missing picture PTS at random access"; return; }
            if (first && time.segment != first->segment) { reason = "Video clock changed at start"; return; }
            if (!first || *time.pts < first->pts) first = Anchor{*time.pts, time.offset, time.segment};
        }
    }
};

// An MFU can hold parameter sets, individual slices, or multiple NALs. Only a
// first VCL slice advances the decode-order index in the MPU timing descriptor.
struct MmtVideoStart {
    struct Picture { unsigned type; bool configured; uint64_t offset; };
    std::optional<uint32_t> mpu;
    bool from_start = false, finished = false, vps = false, sps = false, pps = false;
    unsigned ordinal = 0;
    std::vector<Picture> initial_pictures;
    std::optional<Time> base;
    std::vector<std::optional<Time>> offsets;
    std::optional<Anchor> first;
    std::string reason;

    void picture(Picture p, size_t index) {
        if (finished || !reason.empty()) return;
        if (!first) {
            if (!p.configured || p.type < 16 || p.type > 21) return;
        } else {
            if (p.type == 8 || p.type == 9) return; // RASL is discarded when starting at the IRAP.
            if (p.type != 6 && p.type != 7) { finished = true; return; }
        }
        if (!base || index >= offsets.size() || !offsets[index]) {
            reason = "Missing MMTS presentation timestamp at video random access"; return;
        }
        const auto pts = *base + *offsets[index];
        if (!first || pts < first->pts) first = Anchor{pts, p.offset, 0};
        if (p.type == 18 || p.type == 20) finished = true; // No leading pictures allowed.
    }

    void resolve_initial() {
        // Recording began at an unknown ordinal. At the next consecutive MPU,
        // the observed pictures form the tail of the previous decode schedule.
        size_t index = offsets.size() >= initial_pictures.size() ? offsets.size() - initial_pictures.size() : offsets.size();
        for (const auto& p : initial_pictures) picture(p, index++);
        initial_pictures.clear();
    }

    void observe(Bytes b, uint64_t position, MmtVideoClock clock) {
        if (mpu != clock.mpu) {
            if (mpu && clock.mpu != *mpu + 1) { reason = "Missing MPU at video start"; return; }
            resolve_initial();
            from_start = mpu.has_value();
            mpu = clock.mpu; ordinal = 0; base.reset(); offsets.clear();
        }
        if (clock.base) base = clock.base;
        if (offsets.empty() && !clock.presentation_offsets.empty())
            offsets.assign(clock.presentation_offsets.begin(), clock.presentation_offsets.end());
        while (!b.empty() && !finished && reason.empty()) {
            if (b.size() < 4) { reason = "Truncated MMTS HEVC NAL length"; return; }
            const size_t size = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (b[2] << 8) | b[3];
            b = b.subspan(4);
            if (size < 2 || size > b.size()) { reason = "Invalid MMTS HEVC NAL size"; return; }
            const unsigned nal = (b[0] >> 1) & 63;
            if (nal == 32) vps = true;
            if (nal == 33) sps = true;
            if (nal == 34) pps = true;
            if (nal < 32 && size >= 3 && (b[2] & 0x80)) {
                if ((b[0] & 1) || (b[1] & 0xf8)) { reason = "Unsupported multilayer MMTS HEVC"; return; }
                Picture p{nal, vps && sps && pps, position};
                if (from_start) picture(p, ordinal);
                else {
                    // The AU count is an eight-bit field.
                    if (initial_pictures.size()==255) { reason = "MMTS video exceeds declared AU count"; return; }
                    initial_pictures.push_back(p);
                    if (initial_pictures.size() == offsets.size()) { resolve_initial(); from_start = true; }
                }
                ++ordinal;
            }
            b = b.subspan(size);
        }
    }
};

struct AudioStart {
    std::vector<uint8_t> prefix;
    std::vector<std::pair<size_t, PacketTime>> stamps;
    std::optional<Anchor> first;
    AudioDelay result;
    void observe(Bytes b, const PacketTime& time) {
        constexpr size_t limit = 32 * 1024;
        stamps.emplace_back(prefix.size(), time);
        const auto n = std::min(b.size(), limit - prefix.size());
        prefix.insert(prefix.end(), b.begin(), b.begin() + n);
        const Bytes bytes = prefix;
        for (size_t i = 0; i + 7 <= bytes.size(); ++i) {
            auto h = adts_header(bytes.subspan(i));
            if (!h || i + h->length + 7 > bytes.size()) continue;
            auto next = adts_header(bytes.subspan(i + h->length));
            if (!next || h->rate != next->rate || h->profile != next->profile) continue;
            const PacketTime* owner = &stamps.front().second;
            for (const auto& [begin, stamp] : stamps) { if (begin > i) break; owner = &stamp; }
            if (!owner->pts) { result.reason = "No PTS for the first complete AAC frame"; return; }
            if (h->profile != 2 || h->samples != 1024) { result.reason = "Expected single-block AAC-LC ADTS"; return; }
            first = Anchor{*owner->pts, owner->offset, owner->segment};
            result.leading_bytes = i;
            result.header = *h;
            return;
        }
        if (prefix.size() == limit) result.reason = "No confirmed ADTS frame at the recording head";
    }
};

std::map<uint16_t, AudioDelay> analyze_mmt_delays(const InputFiles& input, const TransportOptions& options,
        const StreamInfo& video, const std::vector<StreamInfo>& audio, uint64_t probe_bytes) {
    MmtVideoStart picture;
    struct Audio {
        std::optional<uint64_t> offset;
        std::unique_ptr<ElementaryWriter> reader;
        AudioDelay result;
    };
    std::map<uint16_t, Audio> starts;
    uint64_t position = 0;
    for (const auto& track : audio) {
        auto& a = starts[track.pid];
        a.reader = std::make_unique<ElementaryWriter>(identify(track),
            [&a, &position](AacLayout layout, size_t index) -> std::ostream* {
                if (index == 0) {
                    if (layout.profile != 2 || !layout.rate || !layout.channels)
                        a.result.reason = "Expected configured MMTS LATM AAC-LC";
                    a.offset = position;
                }
                return nullptr;
            }, [](const std::string&) {});
    }
    auto need_audio = [](const Audio& a) { return a.result.reason.empty() && !(a.offset && a.reader->part_pts(0)); };
    std::set<uint16_t> routed;
    ElementaryConsumer head{
        [&](const std::vector<StreamInfo>& streams) {
            routed.clear();
            for (const auto& s : streams)
                if (s.same_component(video) || std::any_of(audio.begin(), audio.end(),
                    [&](const auto& a) { return a.same_component(s); })) routed.insert(s.pid);
        },
        [&](uint16_t pid) { return routed.contains(pid) && (pid==video.pid ?
            !picture.finished && picture.reason.empty() : need_audio(starts.at(pid))); }, {},
        [&](uint16_t pid) {
            if (pid == video.pid && !picture.finished) picture.reason = "Discontinuity at video start";
            if (auto it = starts.find(pid); it != starts.end() && need_audio(it->second))
                it->second.result.reason = "Discontinuity at audio start";
        },
        [&](uint16_t pid, Bytes b, const PacketTime& t) {
            position = t.offset; starts.at(pid).reader->write(b,t);
        },
        [&](uint16_t, Bytes b, uint64_t pos, MmtVideoClock clock) { picture.observe(b,pos,clock); }
    };
    Demuxer reader(options, [](const std::string&) {}, {}, &head);
    reader.read(input, {probe_bytes, [&] {
        return !picture.reason.empty() || (picture.finished &&
            std::none_of(starts.begin(), starts.end(), [&](const auto& p) { return need_audio(p.second); }));
    }});
    std::map<uint16_t, AudioDelay> results;
    for (auto& [pid, a] : starts) {
        auto& r = a.result;
        if (!picture.reason.empty()) r.reason = picture.reason;
        else if (!picture.finished || !picture.first) r.reason = "No complete timestamped MMTS random-access GOP in probe";
        else if (r.reason.empty()) {
            if (need_audio(a)) r.reason = "No timestamp for first configured MMTS AAC frame";
            else {
                r.audio_pts = *a.reader->part_pts(0); r.audio_offset = *a.offset;
                r.video_pts = picture.first->pts; r.video_offset = picture.first->offset;
                r.value = r.audio_pts - r.video_pts;
            }
        }
        results.emplace(pid,std::move(r));
    }
    return results;
}
}

int64_t delay_ms(Time delay) { return (delay + (delay < 0 ? -500 : 500)) / 1000; }

std::map<uint16_t, AudioDelay> analyze_delays(const InputFiles& input,
        const TransportOptions& options, const StreamInfo& video, const std::vector<StreamInfo>& audio,
        uint64_t probe_bytes) {
    if (video.asset_type == "hev1") return analyze_mmt_delays(input, options, video, audio, probe_bytes);
    VideoStart picture;
    std::map<uint16_t, AudioStart> starts;
    struct LatmStart {
        std::optional<uint64_t> offset;
        std::optional<unsigned> segment;
        std::unique_ptr<ElementaryWriter> reader;
        AudioDelay result;
        bool done() const { return !result.reason.empty() || (offset && reader->part_pts(0)); }
    };
    std::map<uint16_t, LatmStart> latm_starts;
    uint64_t current_offset = 0;
    unsigned current_segment = 0;
    for (const auto& a : audio) {
        if (a.type == 0x11) {
            auto& l = latm_starts[a.pid];
            l.reader = std::make_unique<ElementaryWriter>(identify(a),
                [&l, &current_offset, &current_segment](AacLayout layout, size_t index) -> std::ostream* {
                    if (index == 0) {
                        if (layout.profile != 2 || !layout.rate || !layout.channels)
                            l.result.reason = "Expected configured LOAS/LATM AAC-LC";
                        l.offset = current_offset;
                        l.segment = current_segment;
                    }
                    return nullptr;
                }, [](const std::string&) {});
        } else {
            starts.try_emplace(a.pid);
        }
    }
    std::set<uint16_t> routed;
    auto interested = [&](uint16_t pid) {
        if (!routed.contains(pid)) return false;
        if (pid == video.pid) return !picture.finished && picture.reason.empty();
        if (auto it = latm_starts.find(pid); it != latm_starts.end()) return !it->second.done();
        const auto& a = starts.at(pid);
        return !a.first && a.result.reason.empty();
    };
    ElementaryConsumer head{
        [&](const std::vector<StreamInfo>& streams) {
            routed.clear();
            for (const auto& s : streams) {
                if (s.same_component(video) || std::any_of(audio.begin(), audio.end(),
                    [&](const auto& a) { return a.same_component(s); })) routed.insert(s.pid);
            }
        }, interested, {},
        [&](uint16_t pid) {
            if (pid == video.pid && !picture.finished) picture.reason = "Discontinuity at video start";
            if (starts.contains(pid) && !starts[pid].first) starts[pid].result.reason = "Discontinuity at audio start";
            if (auto it = latm_starts.find(pid); it != latm_starts.end() && !it->second.done())
                it->second.result.reason = "Discontinuity at audio start";
        },
        [&](uint16_t pid, Bytes bytes, const PacketTime& t) {
            if (pid == video.pid) picture.observe(video.type, bytes, t);
            else if (auto it = latm_starts.find(pid); it != latm_starts.end()) {
                current_offset = t.offset;
                current_segment = t.segment;
                it->second.reader->write(bytes, t);
            } else {
                starts.at(pid).observe(bytes, t);
            }
        }};
    Demuxer reader(options, [](const std::string&) {}, {}, &head);
    reader.read(input, {probe_bytes, [&] {
        return !picture.reason.empty() || (picture.finished &&
            std::none_of(starts.begin(), starts.end(), [&](const auto& p) {
                return !p.second.first && p.second.result.reason.empty();
            }) &&
            std::none_of(latm_starts.begin(), latm_starts.end(), [&](const auto& p) {
                return !p.second.done();
            }));
    }});
    if (picture.multiple_sublayers)
        std::cerr << warning_label << " HEVC has multiple temporal sublayers; video reference assumes full-rate decoding\n";
    std::map<uint16_t, AudioDelay> results;
    for (auto& [pid, a] : starts) {
        auto& r = a.result;
        if (!picture.reason.empty()) r.reason = picture.reason;
        if (r.reason.empty()) {
            if (!picture.finished || !picture.first) r.reason = "No complete timestamped random-access GOP in probe";
            else if (!a.first) r.reason = "No confirmed audio start in probe";
            else if (picture.first->segment != a.first->segment) r.reason = "Starts are in different clock segments";
            else {
                r.audio_pts = a.first->pts; r.video_pts = picture.first->pts;
                r.audio_offset = a.first->offset; r.video_offset = picture.first->offset;
                r.value = r.audio_pts - r.video_pts;
            }
        }
        results.emplace(pid, std::move(r));
    }
    for (auto& [pid, l] : latm_starts) {
        auto& r = l.result;
        if (!picture.reason.empty()) r.reason = picture.reason;
        if (r.reason.empty()) {
            if (!picture.finished || !picture.first) r.reason = "No complete timestamped random-access GOP in probe";
            else if (!l.offset || !l.reader->part_pts(0)) r.reason = "No timestamp for first configured LOAS/LATM AAC frame in probe";
            else if (picture.first->segment != *l.segment) r.reason = "Starts are in different clock segments";
            else {
                r.audio_pts = *l.reader->part_pts(0); r.video_pts = picture.first->pts;
                r.audio_offset = *l.offset; r.video_offset = picture.first->offset;
                r.value = r.audio_pts - r.video_pts;
            }
        }
        results.emplace(pid, std::move(r));
    }
    return results;
}
}
