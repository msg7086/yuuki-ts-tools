#include "bdmv.hpp"
#include "cli_io.hpp"
#include "bit_reader.hpp"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;
namespace ts_tools {
namespace {
// Each nested section owns only the bytes inside its declared length.
struct Fields {
    Bytes data;
    Bytes take(size_t n) {
        if (n > data.size()) throw std::runtime_error("Truncated Blu-ray metadata section");
        auto result = data.first(n);
        data = data.subspan(n);
        return result;
    }
    uint32_t integer(unsigned n) {
        uint32_t result = 0;
        for (auto b : take(n)) result = (result << 8) | b;
        return result;
    }
    std::string str(size_t n) {
        auto s = take(n);
        return {s.begin(), s.end()};
    }
    Fields section(unsigned length_bytes) { return {take(integer(length_bytes))}; }
};
std::vector<uint8_t> metadata(const fs::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 0 || size > 16 * 1024 * 1024)
        throw std::runtime_error("Missing or oversized Blu-ray metadata: " + utf8(path));
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size))
        throw std::runtime_error("Cannot read Blu-ray metadata: " + utf8(path));
    return bytes;
}
Fields at(Bytes file, uint32_t offset) {
    if (offset >= file.size()) throw std::runtime_error("Blu-ray metadata offset outside file");
    return {file.subspan(offset)};
}
void header(Fields& f, std::string_view magic) {
    if (f.str(4) != magic) throw std::runtime_error("Invalid " + std::string(magic) + " signature");
    const auto version = f.str(4);
    if (version != "0100" && version != "0200" && version != "0300")
        throw std::runtime_error("Unsupported Blu-ray metadata version " + version);
}
void limit(BdPlaylist& pl, std::string reason) {
    if (pl.limitation.empty()) pl.limitation = std::move(reason);
}
void read_item(Fields item, BdPlaylist& pl, unsigned angle) {
    BdItem it{};
    it.clip = item.str(5);
    if (it.clip.find_first_not_of("0123456789") != it.clip.npos || item.str(4) != "M2TS")
        throw std::runtime_error("Invalid or unsupported Blu-ray clip identifier");
    const auto flags = item.integer(2);
    it.connection = flags & 15;
    if (it.connection != 1 && it.connection != 5 && it.connection != 6)
        limit(pl, "unsupported PlayItem connection");
    it.stc = item.integer(1);
    it.in = item.integer(4);
    it.out = item.integer(4);
    if (it.out < it.in) throw std::runtime_error("Invalid PlayItem IN/OUT range");
    item.take(9);
    const auto still_mode = item.integer(1);
    if (still_mode) {
        if (still_mode > 2) limit(pl, "unknown still mode");
        pl.timeline_limitation = still_mode > 2 ? "unknown still mode" : "still playback";
    }
    item.take(2);
    if (flags & 16) {
        const auto count = item.integer(1);
        if (!count || angle > count) throw std::runtime_error("Selected angle outside PlayItem angle list");
        pl.angles = pl.angles ? std::min(pl.angles,count) : count;
        item.take(1);
        for (unsigned n = 2; n <= count; ++n) {
            const auto name = item.str(5), codec = item.str(4);
            const auto stc = item.integer(1);
            if (name.find_first_not_of("0123456789") != name.npos || codec != "M2TS")
                throw std::runtime_error("Invalid angle clip reference");
            if (n == angle) { it.clip = name; it.stc = static_cast<uint8_t>(stc); }
        }
    }
    auto stn = item.section(2);
    stn.take(2);
    auto counts = stn.take(8);
    stn.take(4);
    if (std::any_of(counts.begin() + 3, counts.end(), [](uint8_t n){ return n != 0; }))
        pl.has_auxiliary = true;
    std::set<uint16_t> pids;
    for (unsigned group = 0; group < 3; ++group) {
        for (unsigned i = 0; i < counts[group]; ++i) {
            auto entry = stn.section(1);
            auto attr = stn.section(1);
            const auto route = entry.integer(1);
            if (route != 1) {
                if (route == 2 || route == 3 || route == 4) {
                    entry.take(route == 2 ? 4 : 3); // Subpath references live outside this PlayItem.
                    pl.has_auxiliary = true;
                } else limit(pl, "unknown STN stream entry type");
                continue;
            }
            std::vector<uint8_t> attributes(attr.data.begin(),attr.data.end());
            StreamInfo info{};
            info.pid = entry.integer(2);
            if (info.pid < 0x10 || info.pid >= 0x1fff || !pids.insert(info.pid).second)
                throw std::runtime_error("Invalid or duplicate primary PID");
            info.type = attr.integer(1);
            info.hdmv = info.type >= 0x80;
            if (group != 0) {
                if (group == 1 || info.type == 0x92) attr.take(1);
                info.language = attr.str(3);
            }
            auto track = std::find_if(pl.tracks.begin(),pl.tracks.end(),[&](const BdTrack& t) {
                return t.group == group && t.slot == i && t.info.type == info.type && t.info.language == info.language;
            });
            if (track == pl.tracks.end()) {
                pl.tracks.push_back({info,group,i,{}});
                track = std::prev(pl.tracks.end());
            }
            auto& runs = track->runs;
            const auto index = pl.items.size();
            if (runs.empty() || runs.back().first_item + runs.back().positions.size() != index ||
                runs.back().attributes != attributes)
                runs.push_back({index,{},std::move(attributes)});
            runs.back().positions.push_back(it.streams.size());
            it.streams.push_back(std::move(info));
        }
    }
    pl.duration += it.out - it.in;
    pl.items.push_back(std::move(it));
}
}

bool is_mpls(const fs::path& path) {
    const auto ext = utf8(path.extension());
    return ext == ".mpls" || ext == ".MPLS";
}
BdPlaylist read_playlist(const fs::path& path, unsigned angle) {
    auto bytes = metadata(path);
    Fields f{bytes};
    header(f, "MPLS");
    auto list = at(bytes, f.integer(4)).section(4);
    auto marks = at(bytes, f.integer(4)).section(4);
    auto ext = f.integer(4);
    BdPlaylist pl{};
    pl.path = path;
    auto app = at(bytes, 40).section(4);
    app.take(1);
    if (app.integer(1) != 1) {
        limit(pl, "non-sequential playback");
        pl.timeline_limitation = "non-sequential playback";
    }
    if (ext) {
        auto extensions = at(bytes, ext).section(4);
        if (!extensions.data.empty()) {
            extensions.take(7);
            const auto count = extensions.integer(1);
            for (unsigned i = 0; i < count; ++i) {
                const auto id = extensions.integer(4);
                extensions.take(8);
                if (id == 0x00010001 || id == 0x00020002) pl.has_auxiliary = true; // PiP metadata or additional SubPaths.
                else if (id != 0x00030005) limit(pl, "unsupported playlist extension"); // UHD static metadata is informational.
            }
        }
    }
    list.take(2);
    const auto item_count = list.integer(2);
    if (!item_count) throw std::runtime_error("Empty Blu-ray playlist");
    const auto subpaths = list.integer(2);
    if (subpaths) pl.has_auxiliary = true;
    std::vector<uint64_t> starts;
    for (unsigned i = 0; i < item_count; ++i) {
        starts.push_back(pl.duration);
        read_item(list.section(2), pl, angle);
    }
    if (!pl.angles) pl.angles = 1;
    if (!angle || angle > pl.angles) throw std::runtime_error("Selected angle outside playlist");
    for (unsigned i = 0; i < subpaths; ++i) list.section(4);
    const auto count = marks.integer(2);
    for (unsigned i = 0; i < count; ++i) {
        Fields mark{marks.take(14)};
        mark.take(1);
        if (mark.integer(1) != 1) continue; // Link marks do not start chapters.
        auto index = mark.integer(2);
        auto time = mark.integer(4);
        if (index >= pl.items.size()) throw std::runtime_error("Invalid chapter PlayItem reference");
        const auto& item = pl.items[index];
        if (time < item.in || time > item.out) throw std::runtime_error("Chapter outside PlayItem range");
        auto position = starts[index] + (time - item.in);
        if (position < pl.duration) pl.chapters.push_back(position);
    }
    std::sort(pl.chapters.begin(), pl.chapters.end());
    pl.chapters.erase(std::unique(pl.chapters.begin(), pl.chapters.end()), pl.chapters.end());
    // Discs often put a final skip-to-end mark just before the end credits finish.
    if (pl.chapters.size() > 1 && pl.duration - pl.chapters.back() < 45000) pl.chapters.pop_back();
    return pl;
}

std::vector<BdTitle> disc_titles(const fs::path& input, const Warning& warn) {
    auto dir = input / "PLAYLIST";
    if (!fs::is_directory(dir)) dir = input / "BDMV" / "PLAYLIST";
    if (!fs::is_directory(dir)) throw std::runtime_error("No BDMV/PLAYLIST directory in " + utf8(input));
    std::vector<BdTitle> titles;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (!e.is_regular_file() || !is_mpls(e.path())) continue;
        try {
            auto pl = read_playlist(e.path());
            titles.push_back({e.path(), pl.duration, pl.items.size(), pl.extraction_limitation(), pl.has_auxiliary});
        } catch (const std::runtime_error& error) {
            warn(utf8(e.path().filename()) + ": " + error.what());
        }
    }
    if (titles.empty()) throw std::runtime_error("No readable MPLS playlists in " + utf8(dir));
    std::sort(titles.begin(), titles.end(), [](const auto& a, const auto& b) {
        return a.duration != b.duration ? a.duration > b.duration : a.path < b.path;
    });
    return titles;
}
std::string bd_timestamp(uint64_t ticks) {
    const auto ms = (ticks + 22) / 45;
    std::ostringstream result;
    result << std::setfill('0') << std::setw(2) << ms / 3600000 << ':' << std::setw(2) << ms / 60000 % 60
           << ':' << std::setw(2) << ms / 1000 % 60 << '.' << std::setw(3) << ms % 1000;
    return result.str();
}
std::string bd_chapter_text(const BdPlaylist& pl) {
    if (!pl.timeline_limitation.empty())
        throw std::runtime_error("Unsupported chapter timeline: " + pl.timeline_limitation);
    std::ostringstream text;
    for (size_t i = 0; i < pl.chapters.size(); ++i) {
        std::ostringstream key;
        key << "CHAPTER" << std::setfill('0') << std::setw(2) << i + 1;
        text << key.str() << '=' << bd_timestamp(pl.chapters[i]) << "\r\n" << key.str() << "NAME=\r\n";
    }
    return text.str();
}

BdClip resolve_clip(const fs::path& playlist, const BdItem& item) {
    auto root = fs::absolute(playlist).lexically_normal().parent_path().parent_path();
    auto disc_file = [&](const char* dir, const char* ext, const char* upper) {
        auto p = root / dir / (item.clip + ext);
        if (!fs::is_regular_file(p)) p.replace_extension(upper);
        if (!fs::is_regular_file(p)) throw std::runtime_error("Missing clip file: " + utf8(p));
        return p;
    };
    BdClip clip{disc_file("STREAM", ".m2ts", ".M2TS"), disc_file("CLIPINF", ".clpi", ".CLPI"), 0, 0, 0};
    const auto bytes = metadata(clip.clpi);
    Fields f{bytes};
    header(f, "HDMV");
    auto seq = at(bytes, f.integer(4)).section(4);
    auto info = at(bytes, 40).section(4);
    info.take(12);
    clip.expected_bytes = uint64_t(info.integer(4)) * 192;
    if (!clip.expected_bytes) throw std::runtime_error("Empty CLPI packet range: " + item.clip);
    seq.take(1);
    const auto atcs = seq.integer(1);
    const auto packet_count = static_cast<uint32_t>(clip.expected_bytes / 192);
    struct Sequence { unsigned id; uint32_t packet, end_packet, start, end; };
    std::vector<Sequence> sequences;
    for (unsigned a = 0; a < atcs; ++a) {
        const auto atc_start = seq.integer(4);
        const auto count = seq.integer(1), first_id = seq.integer(1);
        if (!count || count + first_id > 256 || atc_start >= packet_count ||
            (!sequences.empty() && atc_start <= sequences.back().packet))
            throw std::runtime_error("Invalid CLPI ATC sequence");
        if (!sequences.empty()) sequences.back().end_packet = atc_start;
        for (unsigned n = 0; n < count; ++n) {
            seq.take(2);
            const auto packet = seq.integer(4), start = seq.integer(4), end = seq.integer(4);
            if (packet < atc_start || packet >= packet_count || start >= end ||
                (n && packet <= sequences.back().packet))
                throw std::runtime_error("Invalid CLPI STC sequence");
            if (n) sequences.back().end_packet = packet;
            sequences.push_back({first_id+n,packet,packet_count,start,end});
        }
    }
    unsigned matches = 0;
    for (const auto& stc : sequences) {
        if (stc.id != item.stc || item.in < stc.start || item.out > stc.end) continue;
        ++matches;
        clip.start = stc.start;
        clip.end = stc.end;
        clip.first_packet = stc.packet;
        clip.end_packet = stc.end_packet;
    }
    if (matches != 1) throw std::runtime_error("Missing or ambiguous CLPI STC sequence in " + item.clip);
    if (item.in < clip.start || item.out > clip.end || item.out <= item.in)
        throw std::runtime_error("PlayItem outside CLPI presentation range: " + item.clip);
    return clip;
}
// CPI timestamps have 256-tick precision. Include the access point before IN and
// stop at the first access point known to be at or beyond OUT, within this STC.
std::pair<uint32_t,uint32_t> check_packet_range(const BdClip& clip, const BdItem& item) {
    auto first = clip.first_packet, end = clip.end_packet;
    if (item.in == clip.start && item.out == clip.end) return {first,end};
    auto video = std::find_if(item.streams.begin(),item.streams.end(),[](const auto& t) {
        return t.type==1 || t.type==2 || t.type==0x1b || t.type==0x24 || t.type==0xea;
    });
    if (video == item.streams.end()) throw std::runtime_error("No main video for CLPI entry-point lookup");
    const auto bytes = metadata(clip.clpi);
    Fields file{bytes};
    file.take(16);
    auto cpi = at(bytes,file.integer(4)).section(4);
    if (cpi.integer(2) % 16 != 1) throw std::runtime_error("Unsupported CLPI entry-point map");
    const auto map = cpi.data;
    cpi.take(1);
    const auto count = cpi.integer(1);
    for (unsigned k=0; k<count; ++k) {
        Bits entry(cpi.take(12),"Truncated CLPI entry-point map");
        if (entry.get(16) != video->pid) continue;
        entry.skip(14);
        const auto nc = entry.get(16), nf = entry.get(18);
        auto table = at(map,entry.get(32));
        const auto body = table.data;
        const auto fine_offset = table.integer(4);
        if (!nc || !nf || fine_offset < 4+8*nc) throw std::runtime_error("Invalid CLPI entry-point array");
        auto coarse = table.take(8*nc);
        auto fine = at(body,fine_offset).take(4*nf);
        uint32_t prev_packet = 0, prev_pts = 0;
        bool found = false;
        for (unsigned i=0; i<nc; ++i) {
            Fields record{coarse.subspan(8*i)};
            const auto c = record.integer(4), base = record.integer(4);
            const auto from = c >> 14, to = i+1<nc ? record.integer(4)>>14 : nf;
            if ((!i && from) || from>=to || to>nf) throw std::runtime_error("Invalid CLPI coarse entry");
            Fields entries{fine.subspan(4*from)};
            for (auto n=from; n<to; ++n) {
                const auto f = entries.integer(4);
                const auto packet = (base & ~0x1ffffu) | (f & 0x1ffff);
                if (packet < clip.first_packet || packet >= clip.end_packet) continue;
                const auto pts = ((c & 0x3ffe)<<18) | (((f>>17)&0x7ff)<<8);
                if (found && (packet < prev_packet || pts < prev_pts)) throw std::runtime_error("Unordered CLPI entry points");
                found = true;
                prev_packet = packet;
                prev_pts = pts;
                if (item.in != clip.start && uint64_t(pts)+255 <= item.in) first = packet;
                if (item.out != clip.end && pts >= item.out) { end = packet; break; }
            }
            if (end != clip.end_packet) break;
        }
        if (!found || first >= end) throw std::runtime_error("No usable CLPI entry points in selected STC");
        return {first,end};
    }
    throw std::runtime_error("Missing CLPI entry-point map for main video");
}

}
