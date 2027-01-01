#include "catalog.hpp"
#include "video_probe.hpp"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace ts_tools {
bool same_track(const StreamInfo& a, const StreamInfo& b) {
    if (a.type != b.type || a.hdmv != b.hdmv || a.asset_type != b.asset_type || a.data_component != b.data_component ||
        a.component_tag != b.component_tag) return false;
    // A TS component tag can follow its stream to a new PID after a PMT change.
    return a.pid == b.pid || (a.asset_type.empty() && a.component_tag >= 0);
}

namespace {
std::string aac_properties(const AacLayout& a) {
    if (!a.rate) return "AAC configuration unknown";
    const char* layout = a.channels == 0 ? "layout unknown" : a.channels == 1 ? "mono" : a.channels == 2 ? "stereo" :
                         a.channels == 6 ? "5.1" : a.channels == 13 ? "22.2" : nullptr;
    std::string result = std::to_string(a.rate) + " Hz, ";
    if (layout) result += std::string(layout) + ", ";
    result += "channel config " + std::to_string(a.channels) + (a.mpeg2 ? ", MPEG-2" : ", MPEG-4") +
              " AAC profile " + std::to_string(a.profile);
    if (a.frame_samples != 1024) result += ", " + std::to_string(a.frame_samples) + " samples/frame";
    return result;
}

struct TrackProbe {
    const ScanOptions& options;
    const Warning& warn;
    std::vector<Track> tracks;
    std::map<char, unsigned> counts;
    std::map<uint16_t, size_t> probing;
    std::map<size_t, std::unique_ptr<ElementaryWriter>> audio;
    std::map<size_t, VideoProbe> video;
    struct ScanPart { size_t track, part; AacLayout layout; };
    std::vector<ScanPart> scan_parts;

    TrackProbe(const ScanOptions& options, const Warning& warn) : options(options), warn(warn) {}

    void print_part(const ScanPart& p) const {
        std::cout << "a" << tracks[p.track].by_type << ": part " << p.part + 1 << ", " << aac_properties(p.layout);
        if (auto pts = audio.at(p.track)->part_pts(p.part)) std::cout << ", source PTS " << *pts << " us";
        else std::cout << ", source PTS unknown";
        std::cout << '\n';
    }

    void configure_audio(size_t index) {
        if (audio.contains(index)) return;
        audio[index] = std::make_unique<ElementaryWriter>(tracks[index].format,
            [this, index](const AacLayout& layout, size_t part) -> std::ostream* {
                auto& t = tracks[index];
                if (t.properties.empty() && layout.rate) t.properties = aac_properties(layout);
                ++t.audio_parts;
                if (options.list_parts) {
                    ScanPart row{index, part, layout};
                    if (t.format.framing == Framing::latm_element) scan_parts.push_back(row);
                    else print_part(row);
                }
                return nullptr;
            }, warn);
    }

    void bind(const std::vector<StreamInfo>& streams) {
        probing.clear();
        for (const auto& info : streams) {
            auto it = std::find_if(tracks.begin(), tracks.end(),
                                   [&](const Track& t) { return same_track(t.info, info); });
            if (it == tracks.end()) {
                const auto format = identify(info);
                tracks.push_back({info, format, unsigned(tracks.size() + 1), ++counts[format.kind]});
                it = std::prev(tracks.end());
            }
            if (it->info.language.empty()) it->info.language = info.language;
            const size_t index = size_t(it - tracks.begin());
            if (it->format.is_aac()) {
                if (!options.list_parts && !it->properties.empty()) continue;
                probing.emplace(info.pid, index);
                configure_audio(index);
            } else if (it->properties.empty() &&
                       (it->format.suffix == ".h264" || it->format.suffix == ".hevc")) {
                probing.emplace(info.pid, index);
                video.try_emplace(index, it->format.suffix == ".hevc", it->format.framing == Framing::nal_lengths);
            } else if (info.asset_type.empty() && ((info.type == 6 && it->format.kind == '?') ||
                       ((info.type == 2 || info.type == 15 || info.type == 0x81 ||
                          (info.hdmv && info.type >= 0x80 && info.type <= 0x86)) && it->properties.empty()))) {
                probing.emplace(info.pid, index);
            }
        }
    }

    void unit(uint16_t pid, Bytes bytes, const PacketTime& time) {
        // A single aggregate MMTS packet may deliver more units after this track is identified.
        const auto selected = probing.find(pid);
        if (selected == probing.end()) return;
        const size_t index = selected->second;
        auto& track = tracks[index];
        if (const auto it = audio.find(index); it != audio.end()) {
            it->second->write(bytes, time);
            if (options.list_parts) return;
        } else if (auto v = video.find(index); v != video.end()) {
            track.properties = v->second.read(bytes);
        } else if (track.format.kind != '?') {
            track.properties = stream_properties(track.info, bytes);
        } else {
            if (is_b24(bytes)) track.format = {'s', "ARIB B24", ".b24"};
            else if (find_ttml(bytes, true)) track.format = {'s', "TTML PES payload", ".bin"};
            if (track.format.kind == 's') track.by_type = ++counts['s'];
        }
        if (track.format.kind == 's' || !track.properties.empty()) probing.erase(pid);
    }
    void reset(uint16_t pid) {
        auto it = probing.find(pid);
        if (it != probing.end() && audio.contains(it->second)) audio.at(it->second)->reset();
        if (it != probing.end() && video.contains(it->second)) video.at(it->second).reset();
    }
    bool ready() const {
        // Sparse private streams and infrequent video parameter sets do not extend a quick probe
        // unless the caller explicitly requested a private subtitle track.
        return !tracks.empty() && std::none_of(probing.begin(), probing.end(), [&](const auto& entry) {
            const auto kind = tracks[entry.second].format.kind;
            return (kind != '?' || options.wait_private) && !video.contains(entry.second);
        });
    }
};
}

Catalog scan_catalog(const InputFiles& input, TransportOptions options, const ScanOptions& scan, const Warning& warn) {
    TrackProbe probe(scan, warn);
    if (scan.list_parts) {
        // Use the same validated pre-PMT A/V routes as demux, without a second full scan.
        std::vector<StreamInfo> first_table;
        ElementaryConsumer tables{
            [&](const auto& streams) { if (first_table.empty()) first_table = streams; },
            [](uint16_t) { return false; }, {}};
        Demuxer head(options, [](const std::string&) {}, {}, &tables);
        head.read(input, {2 * 1024 * 1024 + 192, [&] { return !first_table.empty(); }});
        options.initial_ts_av = head.initial_ts_av();
        if (!options.initial_ts_av.empty()) probe.bind(first_table);
    }
    ElementaryConsumer inventory{
        [&](const auto& streams) { probe.bind(streams); },
        [&](uint16_t pid) { return probe.probing.contains(pid); },
        [&](uint16_t pid, Bytes b) { probe.unit(pid, b, {}); },
        [&](uint16_t pid) { probe.reset(pid); },
        [&](uint16_t pid, Bytes b, const PacketTime& time) { probe.unit(pid, b, time); }};
    Demuxer reader(options, warn, {}, &inventory);
    ReadLimits limits;
    limits.bytes = scan.max_bytes;
    if (scan.timeout || scan.stop_when_ready) {
        const auto deadline = scan.timeout ? std::optional(std::chrono::steady_clock::now() + *scan.timeout) : std::nullopt;
        limits.stop = [&, deadline] {
            return (scan.stop_when_ready && probe.ready()) ||
                   (deadline && std::chrono::steady_clock::now() >= *deadline);
        };
    }
    const bool eof = reader.read(input, limits);
    for (const auto& part : probe.scan_parts) probe.print_part(part);
    if (probe.tracks.empty()) {
        if (scan.max_bytes != UINT64_MAX)
            throw std::runtime_error("No track table for the selected service in probe (" +
                                     std::to_string(reader.bytes_read()) + " bytes read). Try --scan=SIZE or --scan=-1");
        throw std::runtime_error("No matching program or tracks found");
    }
    // A UHD picture can occupy more than the entire probe. Its SPS and the
    // following NAL may already be complete inside the still-open PES.
    if (!eof) {
        for (auto [pid, index] : probe.probing) {
            auto v = probe.video.find(index);
            if (v == probe.video.end()) continue;
            const auto prefix = reader.pending_pes_payload(pid);
            if (!prefix.empty()) probe.tracks[index].properties = v->second.read(prefix);
        }
    }
    for (auto& [index, v] : probe.video) {
        auto& properties = probe.tracks[index].properties;
        if (properties.empty()) properties = v.finish(eof);
        if (properties.empty()) properties = "resolution unknown, frame rate unknown";
    }
    for (auto& t : probe.tracks)
        if (t.format.is_aac() && t.properties.empty()) t.properties = "sample rate and channel layout unknown";
    const char* name = reader.packet_size() < 0 ? "MMTS" : reader.packet_size() == 192 ? "M2TS" : "TS";
    return {std::move(probe.tracks), name, reader.service().value(), reader.initial_ts_av(),
            reader.services(), reader.bytes_read()};
}
}
