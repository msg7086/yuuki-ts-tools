#include "delay.hpp"
#include <algorithm>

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
                    if (b[i+5] & 0x0e) {
                        reason = "Video reference unverified for HEVC with multiple temporal sublayers";
                        return;
                    }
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
}

int64_t delay_ms(Time delay) { return (delay + (delay < 0 ? -500 : 500)) / 1000; }

std::map<uint16_t, AudioDelay> analyze_delays(const std::filesystem::path& input,
        const TransportOptions& options, const StreamInfo& video, const std::vector<StreamInfo>& audio) {
    VideoStart picture;
    std::map<uint16_t, AudioStart> starts;
    for (const auto& a : audio) starts.try_emplace(a.pid);
    std::set<uint16_t> routed;
    auto interested = [&](uint16_t pid) {
        if (!routed.contains(pid)) return false;
        if (pid == video.pid) return !picture.finished && picture.reason.empty();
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
        },
        [&](uint16_t pid, Bytes bytes, const PacketTime& t) {
            if (pid == video.pid) picture.observe(video.type, bytes, t);
            else starts.at(pid).observe(bytes, t);
        }};
    Demuxer reader(options, [](const std::string&) {}, {}, &head);
    reader.read(input, 16 * 1024 * 1024);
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
    return results;
}
}
