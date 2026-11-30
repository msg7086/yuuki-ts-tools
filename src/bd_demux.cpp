#include "bdmv.hpp"
#include "elementary.hpp"
#include "audio_probe.hpp"
#include "bit_reader.hpp"
#include "cli_io.hpp"
#include "check.hpp"

#include <algorithm>
#include <stdexcept>
#include <tuple>

namespace ts_tools {
namespace {
// Native video can start at an internal edit only if the first PES supplies its own decoder setup.
bool independent_picture(uint8_t type, Bytes b) {
    bool sequence = false, closed = false, vps = false, sps = false, pps = false;
    for (size_t i = 0; i + 5 < b.size(); ++i) {
        if (b[i] || b[i+1] || b[i+2] != 1) continue;
        const auto code = b[i+3];
        if (type == 0x02) {
            if (code == 0xb3) sequence = true;
            if (code == 0xb8 && i + 7 < b.size()) closed = b[i+7] & 0x40;
            if (code == 0) return sequence && closed && ((b[i+5] >> 3) & 7) == 1;
        } else if (type == 0x1b) {
            const auto nal = code & 31;
            if (nal == 7) sps = true;
            if (nal == 8) pps = true;
            if (nal >= 1 && nal <= 5) return sps && pps && nal == 5;
        } else if (type == 0x24) {
            const auto nal = (code >> 1) & 63;
            if (nal == 32) vps = true;
            if (nal == 33) sps = true;
            if (nal == 34) pps = true;
            if (nal < 32) return vps && sps && pps && (nal == 19 || nal == 20);
        }
    }
    return false;
}
// Blu-ray AC-3 is 48 kHz. DTS core and HD extension frames each have a size in their own header.
bool single_audio_frame(uint8_t type, Bytes b) {
    if (b.size() < 10) return false;
    if (type == 0x81) {
        constexpr unsigned kbps[]{32,40,48,56,64,80,96,112,128,160,192,224,256,320,384,448,512,576,640};
        const unsigned code = b[4] >> 1;
        return b[0] == 0x0b && b[1] == 0x77 && code < std::size(kbps) && b.size() == 4 * kbps[code];
    }
    if (type != 0x82 && type != 0x85 && type != 0x86) return false;
    if (b[0] == 0x7f && b[1] == 0xfe && b[2] == 0x80 && b[3] == 1)
        return b.size() == 1u + ((b[5] & 3u) << 12 | b[6] << 4 | b[7] >> 4);
    if (type == 0x82 || b[0] != 0x64 || b[1] != 0x58 || b[2] != 0x20 || b[3] != 0x25) return false;
    const bool wide = b[5] & 0x20;
    const unsigned first = wide ? 55 : 51, count = wide ? 20 : 16;
    unsigned length = 0;
    for (unsigned bit = first; bit < first + count; ++bit)
        length = (length << 1) | ((b[bit / 8] >> (7 - bit % 8)) & 1);
    return b.size() == length + 1;
}

// Read the Advanced Profile headers up to the first picture. Only the first six
// unescaped sequence bytes are needed to locate the interlace flag.
struct Vc1Picture {
    bool interlaced = false;
    enum Type { other, intra, bi, b_picture };
    Type inspect(Bytes unit, bool require_setup) {
        bool sequence = false, entry = false;
        for (size_t i=0; i+4<unit.size(); ++i) {
            if (unit[i] || unit[i+1] || unit[i+2]!=1) continue;
            const auto code = unit[i+3];
            if (code==0x0f) {
                std::array<uint8_t,6> data{};
                unsigned used=0, zeros=0;
                for (size_t j=i+4; j<unit.size() && used<data.size(); ++j) {
                    const auto v=unit[j];
                    if (zeros>=2 && v==3) { zeros=0; continue; }
                    if (zeros>=2 && v==1) return other;
                    data[used++]=v;
                    zeros = v ? 0 : zeros+1;
                }
                sequence = used==data.size() && (data[0]>>6)==3;
                if (sequence) interlaced = data[5]&0x40;
            } else if (code==0x0e) entry=sequence;
            else if (code==0x0d) {
                if (require_setup && !entry) return other;
                Bits bits(unit.subspan(i+4),"Truncated VC-1 picture");
                if (interlaced && bits.get(1) && bits.get(1)) {
                    const auto fields=bits.get(3);
                    return fields==0 ? intra : other;
                }
                if (!bits.get(1)) return other; // P
                if (!bits.get(1)) return b_picture;
                if (!bits.get(1)) return intra;
                return !bits.get(1) ? bi : other;
            }
        }
        return other;
    }
};

struct Cut {
    Vc1Picture vc1;
    bool in_range = false, past_out = false;
    bool accept(const BdItem& item, const BdClip& clip, const StreamInfo& info, char kind,
                Bytes unit, const PacketTime& time) {
        const bool head = item.in != clip.start, tail = item.out != clip.end;
        if (!head && !tail) return true;
        if (!time.raw_pts90) throw std::runtime_error("Missing PES timestamp at clip edit: " + item.clip);
        const auto pts = unwrap90(*time.raw_pts90,int64_t(item.in)+item.out) / 2;
        const bool before = head && pts < item.in, after = tail && pts >= item.out;
        if (kind == 'a') {
            if (!single_audio_frame(info.type, unit))
                throw std::runtime_error("Internal audio edits require one timestamped AC-3/DTS frame per PES");
            return !before && !after;
        }
        if (kind != 'v') throw std::runtime_error("Internal subtitle edits are unsupported");
        if (info.type==0xea && before && in_range) {
            const auto type = vc1.inspect(unit,false);
            if (type==Vc1Picture::b_picture || type==Vc1Picture::bi) return false;
        }
        if (before && in_range) throw std::runtime_error("Open GOP crosses PlayItem IN");
        if (after) past_out = true;
        if (before || after) return false;
        if (past_out) throw std::runtime_error("Reordered video crosses PlayItem OUT");
        if (!in_range && head && (pts != item.in || !(info.type == 0xea ?
            vc1.inspect(unit,true) == Vc1Picture::intra : independent_picture(info.type, unit))))
            throw std::runtime_error("Video IN requires a closed random-access picture with in-band configuration");
        in_range = true;
        return true;
    }
};

struct DolbyCut {
    std::optional<int64_t> next;
    bool first = true;
    void begin(bool seamless) { first=true; if (!seamless) next.reset(); }

    bool accept(Bytes b, const PacketTime& t, const BdItem& item, int64_t origin, bool same_source) {
        if (!t.raw_pts90) throw std::runtime_error("Missing Dolby PES timestamp at edit");
        const auto pts=unwrap90(*t.raw_pts90,int64_t(item.in)+item.out);
        if (pts < int64_t(item.in)*2 || pts >= int64_t(item.out)*2) return false;
        const bool lossless=t.pes_stream_id_extension==0x72;
        int duration=75; // One TrueHD AU at 48/96/192 kHz lasts 1/1200 s.
        if (lossless) {
            if (b.size()<8 || b.size()!=2u*((b[0]&15)*256+b[1]))
                throw std::runtime_error("TrueHD edits require one timestamped access unit per PES");
        } else {
            const auto h=ac3_header(b);
            if (!h || h->bytes!=b.size() || h->rate!=48000) throw std::runtime_error("Invalid companion AC-3 frame at edit");
            duration=2880;
        }
        const auto title_pts=pts+origin;
        if (first && next && title_pts + duration/2 < *next) return false;
        if (next && std::abs(title_pts-*next) > duration/2)
            throw std::runtime_error("Unresolved Dolby audio gap or overlap at playlist edit");
        if (lossless && first && !(next && same_source) &&
            (b.size()<14 || b[4]!=0xf8 || b[5]!=0x72 || b[6]!=0x6f || b[7]!=0xba ||
             b[8]>>4>2 || b[12]!=0xb7 || b[13]!=0x52))
            throw std::runtime_error("Independent TrueHD IN requires a major sync access unit");
        first=false;
        next=title_pts+duration;
        return true;
    }
};

// A seamless branch can store the same audio interval on both sides of a cut.
// Keep a frame clock across the branch, including both halves of a DTS-HD access unit.
struct AudioJoin {
    std::optional<int64_t> next;
    std::optional<uint64_t> core_pts;
    bool keep_core = true, at_seam = false;

    void begin(bool seamless) {
        if (!seamless) next.reset();
        at_seam = seamless && next.has_value();
        core_pts.reset();
    }
    bool accept(const StreamInfo& info, Bytes b, const PacketTime& time, int64_t origin) {
        if (!time.raw_pts90 || !single_audio_frame(info.type, b))
            throw std::runtime_error("Seamless audio requires individually timestamped AC-3/DTS frames");
        if (b[0] == 0x64) {
            if (core_pts != time.raw_pts90) throw std::runtime_error("DTS-HD extension has no matching core at clip boundary");
            return keep_core;
        }
        int duration = 2880; // 1536 AC-3 samples at 48 kHz.
        if (info.type != 0x81) {
            if (((b[8] >> 2) & 15) != 13) throw std::runtime_error("Seamless DTS requires a 48 kHz core");
            const int blocks = 1 + ((b[4] & 1) << 6 | b[5] >> 2);
            duration = blocks * 60; // 32 samples per block at 48 kHz, on the 90 kHz clock.
        }
        const auto pts = origin + static_cast<int64_t>(*time.raw_pts90);
        if (!next) next = pts;
        core_pts = time.raw_pts90;
        keep_core = true;
        if (at_seam) {
            const auto overlap = *next - pts;
            if (overlap < -duration / 2 || overlap > 2 * duration)
                throw std::runtime_error("Unresolved audio gap or overlap at seamless PlayItem");
            if (overlap >= duration / 2) {
                keep_core = false;
                return false;
            }
            at_seam = false;
        }
        *next += duration;
        return true;
    }
};
}

void demux_playlist(const BdPlaylist& pl, const std::vector<BdSelection>& selected, const Warning& warn) {
    if (!pl.extraction_limitation().empty()) throw std::runtime_error("Unsupported playlist extraction: " + pl.extraction_limitation());
    std::map<const ElementaryWriter*, AudioJoin> audio_clocks;
    std::map<const ElementaryWriter*, DolbyCut> dolby;
    uint64_t title_time = 0;
    for (size_t index = 0; index < pl.items.size(); ++index) {
        const auto& item = pl.items[index];
        const bool seamless = index && item.connection != 1;
        auto joined = [&](const BdRun& run) {
            return (seamless && run.first_item < index) || (index+1 < run.first_item + run.positions.size() &&
                                                           pl.items[index+1].connection != 1);
        };
        const int64_t origin = (static_cast<int64_t>(title_time) - item.in) * 2;
        const int64_t midpoint90 = int64_t(item.in) + item.out;
        title_time += item.out - item.in;
        std::vector<const BdSelection*> active;
        for (const auto& s : selected)
            if (index >= s.run->first_item && index-s.run->first_item < s.run->positions.size()) active.push_back(&s);
        if (active.empty()) continue;
        const auto clip = resolve_clip(pl.path, item);
        if (std::filesystem::file_size(clip.stream) != clip.expected_bytes)
            throw std::runtime_error("M2TS length does not match CLPI: " + item.clip);
        std::map<uint16_t, std::vector<const BdSelection*>> routes;
        std::map<uint16_t, const StreamInfo*> streams;
        std::map<uint16_t, Cut> cuts;
        std::map<const ElementaryWriter*, uint64_t> start_bytes;
        for (const auto* selection : active) {
            const auto& s = *selection;
            const auto& info = item.streams.at(s.run->positions[index-s.run->first_item]);
            if (info.type == 0x83) dolby[s.writer].begin(seamless && s.run->first_item < index);
            if (s.kind == 's' && (item.in != clip.start || item.out != clip.end))
                throw std::runtime_error("Internal subtitle edits are unsupported: " + item.clip);
            routes[info.pid].push_back(&s);
            streams.emplace(info.pid, &info);
            start_bytes.emplace(s.writer, s.writer->bytes_written());
            s.writer->reset();
            if (s.kind == 'a') audio_clocks[s.writer].begin(seamless && s.run->first_item < index);
        }
        ElementaryConsumer media{
            [&](const std::vector<StreamInfo>& pmt) {
                for (const auto& [pid, info] : streams) {
                    if (std::none_of(pmt.begin(), pmt.end(), [&](const auto& s){ return s.pid == pid && s.type == info->type; }))
                        throw std::runtime_error("Clip PMT disagrees with playlist track in " + item.clip);
                }
            },
            [&](uint16_t pid){ return routes.contains(pid); }, {},
            [&](uint16_t pid){ for (const auto* s : routes.at(pid)) s->writer->reset(); },
            [&](uint16_t pid, Bytes unit, const PacketTime& time) {
                const auto& destinations = routes.at(pid);
                const auto& s = *destinations.front();
                const auto& info = *streams.at(pid);
                try {
                    if (info.type == 0x83 && (joined(*s.run) || item.in!=clip.start || item.out!=clip.end)) {
                        const bool adjacent = index && pl.items[index-1].clip==item.clip && pl.items[index-1].stc==item.stc &&
                                              pl.items[index-1].out==item.in;
                        for (const auto* dest : destinations) {
                            auto* writer=dest->writer;
                            const auto run_index = index - dest->run->first_item;
                            const bool same_pid = run_index && pl.items[index-1].streams.at(
                                dest->run->positions[run_index-1]).pid == pid;
                            if (writer->selects_dolby_substream(time.pes_stream_id_extension) &&
                                dolby[writer].accept(unit,time,item,origin,adjacent && same_pid))
                                writer->write(unit,time);
                        }
                        return;
                    }
                    if (info.type == 0x80) {
                        const bool trim = joined(*s.run) || item.in != clip.start || item.out != clip.end;
                        for (const auto* dest : destinations)
                            dest->writer->write_bd_pcm(unit, time, trim ? std::optional(item.in) : std::nullopt,
                                                      trim ? std::optional(item.out) : std::nullopt);
                        return;
                    }
                    if (!cuts[pid].accept(item, clip, info, s.kind, unit, time)) return;
                    if (joined(*s.run) && s.kind == 'a' && !audio_clocks[s.writer].accept(info, unit, time, origin)) return;
                } catch (const std::runtime_error& error) {
                    throw std::runtime_error(item.clip + ".m2ts PID " + std::to_string(pid) + ": " + error.what());
                }
                for (const auto* dest : destinations) {
                    if (info.type == 0x90) dest->writer->write_bd_pgs(unit, time, midpoint90, origin);
                    else dest->writer->write(unit, time);
                }
            }
        };
        TransportOptions options;
        options.packet_size = 192;
        options.disc_clip = true;
        options.initial_ts_av = item.streams;
        Demuxer reader(options, warn, {}, &media);
        reader.read(InputFiles(clip.stream, uint64_t(clip.first_packet)*192, uint64_t(clip.end_packet)*192));
        if (!reader.has_pmt()) throw std::runtime_error("Missing Blu-ray PMT in " + item.clip);
        for (const auto* selection : active) {
            const auto& s = *selection;
            if (s.kind != 's' && s.writer->bytes_written() == start_bytes.at(s.writer))
                throw std::runtime_error("Selected A/V output has no units in PlayItem " + item.clip +
                                         " on PID " + std::to_string(item.streams[s.run->positions[index-s.run->first_item]].pid));
        }
    }
}

bool check_playlist(const BdPlaylist& pl, std::ostream& out, std::ostream& log) {
    if (!pl.limitation.empty()) throw std::runtime_error("Unsupported playlist check: " + pl.limitation);
    std::set<std::tuple<std::string,uint32_t,uint32_t>> checked;
    bool damaged = false;
    for (size_t i = 0; i < pl.items.size(); ++i) {
        const auto& item = pl.items[i];
        const auto clip = resolve_clip(pl.path, item);
        const auto [first,end] = check_packet_range(clip,item);
        if (!checked.emplace(item.clip,first,end).second) continue;
        const auto heading = "PlayItem " + std::to_string(i + 1) + " (" + item.clip + ".m2ts)";
        StreamCheck report(log, heading);
        const auto size = std::filesystem::file_size(clip.stream);
        if (size != clip.expected_bytes) report.event("BDMV_CLIP_LENGTH", std::min<uint64_t>(size, clip.expected_bytes));
        TransportOptions options;
        options.packet_size = 192;
        options.check = &report;
        options.disc_clip = true;
        Demuxer reader(options, {}, {});
        const uint64_t start_byte = uint64_t(first)*192;
        const uint64_t end_byte = std::min<uint64_t>(size,uint64_t(end)*192);
        // Warm up PAT/PMT and packet continuity just before an internal access point.
        const auto warm = std::max(clip.first_packet, first > 8192 ? first-8192 : 0u);
        if (end_byte <= start_byte) {
            out << heading << "  main clip window missing  ";
            damaged |= report.summary(out);
            continue;
        }
        report.begin_at(start_byte);
        if (end_byte >= uint64_t(warm)*192 + 384)
            reader.read(InputFiles(clip.stream, uint64_t(warm)*192,end_byte));
        if (!reader.has_pmt()) report.event("BDMV_MISSING_PMT", start_byte);
        out << heading << "  main clip bytes [" << start_byte << ", " << end_byte << ")  ";
        damaged |= report.summary(out);
    }
    return damaged;
}
}
