#include "cli_io.hpp"
#include "bdmv.hpp"
#include "catalog.hpp"
#include "check.hpp"
#include "elementary.hpp"
#include "delay.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace ts_tools;
namespace {
constexpr auto help = R"help(tst - list or extract tracks from transport streams and Blu-ray playlists

Usage: tst [--service NUMBER] INPUT [TITLE] [--check] [--list | --scan | --demux | SELECTOR OUTPUT ...]
       tst AUDIO_PART+AUDIO_PART[+...] OUTPUT.{aac,loas,ac3,dts}

  tst recording.ts
  tst recording.ts v: video.m2v a2: commentary.aac
  tst "part1.ts+part2.ts" v: video.m2v a: audio.aac
  tst "part+1.ts" + "part+2.ts" --check
  tst "part1.aac+part2.aac" joined.aac
  tst recording.mmts v1:video.hevc a:audio.loas
  tst Movie/BDMV
  tst Movie/BDMV "1)"
  tst Movie/BDMV "1)" --check
  tst Movie/BDMV/PLAYLIST/00800.mpls 1: chapters.txt

Selectors: 1:, 2:, ... in listing order, or v:, a:, s: and v2:, a2:, s2:, ...
The output extension selects the elementary stream format. List tracks to see
available extensions. MPEG-2/HEVC + ADTS AAC uses delay compensation.
--list (default) probes up to 16 MiB or 1 second of a recording, whichever comes first.
--scan[=SIZE] sets the probe size (e.g. 64M, 1G, or -1 for the whole recording).
  Without SIZE, --scan reads the whole recording. With listing output it also lists
  late tracks and AAC configuration changes.
--demux extracts the first video and all supported audio and subtitle tracks.
--check scans all TS/M2TS PIDs or MMTS packet IDs, including main-clip access-point windows of Blu-ray titles.
--analyze-delay reports AAC timing without extracting files.
--angle N selects a Blu-ray angle (default 1).
--video N selects the reference video. --audio N selects an audio track for analysis.
--keep-delay keeps complete AAC frames and marks each output with its delay.
AAC extraction splits on configuration changes by default. --no-split-on-config-change writes one file per track.
-h, --help    Show help
)help";

struct Request {
    char kind;
    unsigned index;
    fs::path path;
};
Request parse_request(std::string selector, fs::path path) {
    char kind = 0;
    if (!selector.empty() && std::string_view("vas").find(selector.front()) != std::string_view::npos) {
        kind = selector.front();
        selector.erase(0, 1);
    }
    unsigned index = kind && selector.empty() ? 1 : number(selector, std::numeric_limits<unsigned>::max());
    if (!index) throw std::runtime_error("Track numbering starts at 1");
    return {kind, index, std::move(path)};
}

struct OutputPart {
    uint64_t begin = 0;
    std::optional<AacLayout> layout;
    size_t source_part = 0;
    unsigned clock_segment = 0;
    std::unique_ptr<OutputFile> file; // The first part uses the original staging file.
    fs::path destination;
};
struct Output {
    fs::path path;
    StreamInfo info;
    OutputFile file;
    ElementaryWriter writer;
    std::vector<OutputPart> parts{1};
    std::optional<Time> keep_video_pts;
    unsigned clock_segment = 0;
    Output(fs::path dest, const Track& t, std::string ext, Warning warn, bool split = false)
        : path(std::move(dest)), info(t.info), file(path),
          writer(t.format, std::move(ext), file.stream, std::move(warn)) {
        if (split && t.format.is_aac()) {
            writer.split_audio([this](const AacLayout& layout, size_t source_part) -> std::ostream* {
                if (parts.back().layout && parts.back().begin < writer.bytes_written()) {
                    stage(parts.back()).seal();
                    auto& part = parts.emplace_back();
                    part.begin = writer.bytes_written();
                    part.file = std::make_unique<OutputFile>(path);
                }
                auto& part = parts.back();
                part.layout = layout;
                part.source_part = source_part;
                part.clock_segment = clock_segment;
                return &stage(part).stream;
            });
        }
    }
    OutputFile& stage(OutputPart& part) { return part.file ? *part.file : file; }
    fs::path part_path(size_t index) const;
};

void list_tracks(const std::vector<Track>& tracks, bool show_parts = false, bool quick = false) {
    for (const auto& t : tracks) {
        std::cout << t.absolute << ": ";
        if (t.format.kind == 'c') {
            std::cout << t.properties << " chapters .txt\n";
            continue;
        }
        if (t.format.kind != '?') std::cout << t.format.kind << t.by_type << ": ";
        const bool unidentified = quick && t.info.type == 6 && t.format.kind == '?' && t.info.asset_type.empty();
        std::cout << (unidentified ? "unidentified private stream" : t.format.name);
        std::cout << (t.info.asset_type.empty() ? " PID 0x" : " packet ID 0x") << std::hex << t.info.pid;
        if (t.info.asset_type.empty()) std::cout << " type 0x" << unsigned(t.info.type);
        else std::cout << " asset " << t.info.asset_type;
        std::cout << std::dec;
        for (auto ext : suffixes(t.format)) std::cout << ' ' << ext;
        if (!t.info.language.empty()) std::cout << " " << t.info.language;
        if (!t.properties.empty()) std::cout << " (" << t.properties << ")";
        if (show_parts && t.audio_parts) std::cout << " [" << t.audio_parts << (t.audio_parts == 1 ? " AAC part]" : " AAC parts]");
        std::cout << '\n';
    }
}

const Track* reference_video(const Catalog& catalog, std::optional<unsigned> number) {
    const Track* found = nullptr;
    for (const auto& t : catalog.tracks) {
        if (t.format.kind != 'v' || (number && t.absolute != *number)) continue;
        if (found) return nullptr;
        found = &t;
    }
    if (!found && number) throw std::runtime_error("No matching reference video track");
    return found;
}

using Delays = std::map<unsigned, AudioDelay>;

bool ascii_equal_ci(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const char x = a[i] >= 'A' && a[i] <= 'Z' ? char(a[i] - 'A' + 'a') : a[i];
        const char y = b[i] >= 'A' && b[i] <= 'Z' ? char(b[i] - 'A' + 'a') : b[i];
        if (x != y) return false;
    }
    return true;
}

uint64_t parse_scan_size(std::string_view text) {
    if (text == "-1") return UINT64_MAX;
    size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') ++digits;
    if (!digits) throw std::runtime_error("Invalid --scan size: " + std::string(text));
    uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + digits, value, 10);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + digits || !value)
        throw std::runtime_error("Invalid --scan size: " + std::string(text));
    const auto suffix = text.substr(digits);
    uint64_t unit = 1;
    if (suffix.empty() || ascii_equal_ci(suffix, "b")) unit = 1;
    else if (ascii_equal_ci(suffix, "k") || ascii_equal_ci(suffix, "kib")) unit = uint64_t{1} << 10;
    else if (ascii_equal_ci(suffix, "m") || ascii_equal_ci(suffix, "mib")) unit = uint64_t{1} << 20;
    else if (ascii_equal_ci(suffix, "g") || ascii_equal_ci(suffix, "gib")) unit = uint64_t{1} << 30;
    else if (ascii_equal_ci(suffix, "kb")) unit = 1000;
    else if (ascii_equal_ci(suffix, "mb")) unit = 1000'000;
    else if (ascii_equal_ci(suffix, "gb")) unit = 1000'000'000;
    else throw std::runtime_error("Invalid --scan size unit: " + std::string(text));
    if (value > (UINT64_MAX - 1) / unit) throw std::runtime_error("--scan size too large: " + std::string(text));
    return value * unit;
}

bool is_scan_size_token(std::string_view text) {
    try {
        (void)parse_scan_size(text);
        return true;
    } catch (const std::runtime_error&) {
        return false;
    }
}

std::string format_bytes_gib(uint64_t bytes) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(bytes >= (uint64_t{1} << 30) ? 1 : 2);
    if (bytes >= (uint64_t{1} << 30)) out << (double(bytes) / double(uint64_t{1} << 30)) << " GiB";
    else if (bytes >= (uint64_t{1} << 20)) out << (double(bytes) / double(uint64_t{1} << 20)) << " MiB";
    else out << bytes << " B";
    return out.str();
}

struct ProgressReporter {
    using Clock = std::chrono::steady_clock;
    uint64_t total = 0;
    bool enabled = false;
    bool printed = false;
    Clock::time_point start = Clock::now();
    Clock::time_point last = start;

    explicit ProgressReporter(uint64_t total_bytes)
        : total(total_bytes), enabled(is_terminal(std::cerr) && total_bytes > 0) {}
    ~ProgressReporter() { finish(); }

    void update(uint64_t done, bool force = false) {
        if (!enabled) return;
        const auto now = Clock::now();
        if (!force && printed && now - last < std::chrono::milliseconds(300)) return;
        last = now;
        const double elapsed = std::max(0.001, std::chrono::duration<double>(now - start).count());
        const double speed_mib = (double(done) / double(uint64_t{1} << 20)) / elapsed;
        const double pct = std::min(100.0, 100.0 * double(done) / double(total));
        std::ostringstream line;
        line << "\rReading: " << format_bytes_gib(done) << " / " << format_bytes_gib(total)
             << " (" << std::fixed << std::setprecision(1) << pct << "%)  "
             << std::setprecision(speed_mib >= 100.0 ? 0 : 1) << speed_mib << " MiB/s";
        if (done > 0 && done < total) {
            const uint64_t eta = static_cast<uint64_t>((double(total - done) / double(done)) * elapsed);
            const uint64_t h = eta / 3600, m = (eta % 3600) / 60, s = eta % 60;
            line << "  ETA ";
            if (h) line << h << ':' << std::setw(2) << std::setfill('0') << m << ':' << std::setw(2) << s;
            else line << std::setw(2) << std::setfill('0') << m << ':' << std::setw(2) << s;
        }
        line << "   ";
        std::cerr << line.str() << std::flush;
        printed = true;
    }

    void finish() {
        if (enabled && printed) {
            std::cerr << '\n' << std::flush;
            printed = false;
        }
    }
};

Delays measure(const InputFiles& input, const TransportOptions& options, const Catalog& catalog,
               std::optional<unsigned> video, const std::set<unsigned>& wanted, uint64_t probe_bytes = 16 * 1024 * 1024) {
    const Track* reference = reference_video(catalog, video);
    Delays results;
    if (!reference) {
        for (auto index : wanted) results[index].reason = "No unique reference video in this service; specify --video if available";
        return results;
    }
    const auto& v = *reference;
    std::vector<StreamInfo> supported;
    std::map<uint16_t, unsigned> indexes;
    for (const auto& t : catalog.tracks) {
        if (!wanted.contains(t.absolute)) continue;
        if (std::count_if(catalog.tracks.begin(), catalog.tracks.end(),
            [&](const Track& item) { return item.info.pid == t.info.pid || item.info.pid == v.info.pid; }) != 2)
            results[t.absolute].reason = "PID reused within recording; ambiguous start";
        else if (catalog.format == "MMTS" ? (v.info.asset_type != "hev1" || t.info.asset_type != "mp4a") :
                 ((v.info.type != 2 && v.info.type != 0x24) || (t.info.type != 15 && t.info.type != 0x11)))
            results[t.absolute].reason = "Unsupported delay analysis for this codec pair";
        else {
            supported.push_back(t.info);
            indexes.emplace(t.info.pid, t.absolute);
        }
    }
    if (!supported.empty()) {
        for (auto& [pid, result] : analyze_delays(input, options, v.info, supported, probe_bytes))
            results.emplace(indexes.at(pid), std::move(result));
    }
    return results;
}

bool print_delays(const Delays& results) {
    bool complete = true;
    for (const auto& [index, r] : results) {
        if (r.value) std::cout << "Track " << index << " delay " << delay_ms(*r.value) << " ms"
            << " (audio PTS " << r.audio_pts << " us at byte " << r.audio_offset
            << ", video PTS " << r.video_pts << " us at byte " << r.video_offset << ")\n";
        else { std::cerr << "Track " << index << ": " << DiagnosticLabel{r.reason} << '\n'; complete = false; }
    }
    return complete;
}

std::string unmarked_stem(const fs::path& path) {
    auto stem = utf8(path.stem());
    const auto space = stem.rfind(' ');
    if (space != stem.npos) {
        const std::string_view tag = std::string_view(stem).substr(space + 1);
        if (tag == "0ms" || (tag.size() >= 4 && (tag.front() == '+' || tag.front() == '-') &&
            tag.ends_with("ms") && tag.substr(1, tag.size() - 3).find_first_not_of("0123456789") == tag.npos))
            stem.resize(space);
    }
    return stem;
}
fs::path delay_filename(const fs::path& path, int64_t ms) {
    return path.parent_path() / path_from_utf8(unmarked_stem(path) + (ms > 0 ? " +" : " ") + std::to_string(ms) + "ms" + utf8(path.extension()));
}

fs::path Output::part_path(size_t index) const {
    if (parts.size() == 1) return path;
    const auto stem = utf8(path.stem());
    auto name = keep_video_pts ? unmarked_stem(path) : stem;
    const auto tag = stem.substr(name.size());
    name += index < 9 ? ".part0" : ".part";
    name += std::to_string(index + 1);
    if (index == 0) name += tag;
    auto target = path.parent_path() / path_from_utf8(name + utf8(path.extension()));
    if (!keep_video_pts || index == 0) return target;
    return delay_filename(target, delay_ms(*writer.part_pts(parts[index].source_part) - *keep_video_pts));
}

struct Planned { const Track* track; fs::path path; std::string ext; };
using Outputs = std::vector<std::unique_ptr<Output>>;

std::string output_extension(const fs::path& path) {
    auto ext = utf8(path.extension());
    for (char& c : ext) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return ext;
}

std::vector<Planned> plan_outputs(const InputFiles& input, const std::vector<Track>& tracks,
                     std::vector<Request> requests, bool automatic, bool in_current_dir = false,
                     std::optional<uint64_t> probe_bytes = std::nullopt) {
    std::vector<Planned> outputs;
    if (automatic) {
        for (const auto& t : tracks) {
            if (t.format.suffix.empty()) {
                std::cerr << "Skipping unsupported track " << t.absolute << '\n';
                continue;
            }
            if (t.format.kind == 'v' && t.by_type > 1 && !t.primary_video_slot) continue;
            const auto& first = input.first();
            auto path = in_current_dir ? first.stem() : first.parent_path() / first.stem();
            path += "." + std::to_string(t.absolute) + std::string(t.format.suffix);
            requests.push_back({0, t.absolute, path});
            if (t.format.framing == Framing::bd_truehd)
                requests.push_back({0, t.absolute, path.replace_extension(".ac3")});
        }
        if (requests.empty()) throw std::runtime_error("No supported tracks to extract");
    }
    for (const auto& r : requests) {
        const auto it = std::find_if(tracks.begin(), tracks.end(), [&](const Track& t) {
            return r.kind ? t.format.kind == r.kind && t.by_type == r.index : t.absolute == r.index;
        });
        if (it == tracks.end()) {
            std::string message = "No matching track for output: " + utf8(r.path);
            if (probe_bytes)
                message += " (within " + format_bytes_gib(*probe_bytes) +
                           " probe). Try a larger --scan=SIZE or --scan=-1";
            throw std::runtime_error(message);
        }
        auto ext = output_extension(r.path);
        if (auto error = conversion_error(it->format, ext); !error.empty()) throw std::runtime_error(error);
        if (input.contains(r.path) || fs::is_directory(r.path))
            throw std::runtime_error("Invalid output destination: " + utf8(r.path));
        outputs.push_back({&*it, r.path, std::move(ext)});
    }
    return outputs;
}

void extract_media(const InputFiles& input, const TransportOptions& options, Outputs& outputs, const Warning& warn) {
    std::map<uint16_t, std::vector<Output*>> routes;
    auto bind = [&](const std::vector<StreamInfo>& streams) {
        routes.clear();
        for (const auto& out : outputs) {
            bool matched = false;
            for (const auto& info : streams) {
                if (!same_track(out->info, info)) continue;
                if (matched) throw std::runtime_error("Ambiguous track identity for " + utf8(out->path));
                routes[info.pid].push_back(out.get());
                matched = true;
            }
        }
    };
    ElementaryConsumer media{bind,
        [&](uint16_t pid) { return routes.contains(pid); },
        [&](uint16_t pid, Bytes bytes) { for (auto* o : routes.at(pid)) o->writer.write(bytes); },
        [&](uint16_t pid) {
            if (const auto it = routes.find(pid); it != routes.end())
                for (auto* o : it->second) {
                    o->writer.reset();
                    if (!o->info.asset_type.empty()) ++o->clock_segment;
                }
        },
        [&](uint16_t pid, Bytes bytes, const PacketTime& time) {
            for (auto* o : routes.at(pid)) {
                if (o->info.asset_type.empty()) o->clock_segment = time.segment;
                else if (time.restart_audio_clock) ++o->clock_segment;
                o->writer.write(bytes, time);
            }
        }};
    ProgressReporter progress(input.total_size());
    ReadLimits limits;
    limits.on_progress = [&](uint64_t bytes) { progress.update(bytes); };
    Demuxer extract(options, warn, {}, &media);
    extract.read(input, limits);
    progress.update(extract.bytes_read(), true);
    progress.finish();
}

Format bd_format(const StreamInfo& info) {
    auto format = identify(info);
    if (format.framing == Framing::bd_pgs) format.suffix = ".sup";
    return format;
}

void publish_outputs(Outputs& outputs, bool automatic, const Warning& warn, const InputFiles& input) {
    std::vector<fs::path> reserved;
    for (const auto& o : outputs) {
        o->writer.finish();
        reserved.push_back(o->path);
    }
    for (const auto& o : outputs)
        if (!automatic && !o->writer.bytes_written()) throw std::runtime_error("No complete media units for " + utf8(o->path));
    for (const auto& o : outputs) {
        if (!o->writer.bytes_written()) {
            warn("No complete media units for " + utf8(o->path));
            continue;
        }
        for (size_t i = 0; i < o->parts.size(); ++i) {
            auto& part = o->parts[i];
            part.destination = o->part_path(i);
            if (o->parts.size() > 1) {
                if (input.contains(part.destination) || fs::is_directory(part.destination))
                    throw std::runtime_error("Invalid output destination: " + utf8(part.destination));
                if (std::any_of(reserved.begin(), reserved.end(),
                                [&](const auto& path) { return same_path(path, part.destination); }))
                    throw std::runtime_error("Duplicate output: " + utf8(part.destination));
                reserved.push_back(part.destination);
            }
            o->stage(part).seal();
        }
    }
    for (const auto& o : outputs) {
        for (size_t i = 0; i < o->parts.size(); ++i) {
            auto& part = o->parts[i];
            if (part.destination.empty()) continue;
            o->stage(part).commit(part.destination);
            const uint64_t end = i + 1 < o->parts.size() ? o->parts[i + 1].begin : o->writer.bytes_written();
            std::cout << utf8(part.destination) << " (" << end - part.begin << " bytes)";
            if (part.layout) {
                if (part.layout->rate)
                    std::cout << " AAC profile " << part.layout->profile << ", " << part.layout->rate
                              << " Hz, channel config " << part.layout->channels;
                else std::cout << " AAC configuration unknown";
                if (auto pts = o->writer.part_pts(part.source_part)) std::cout << ", source PTS " << *pts << " us";
                else std::cout << ", source PTS unknown";
            }
            std::cout << '\n';
        }
    }
}

bool run_playlist(const fs::path& path, std::vector<Request> requests, bool automatic, bool check, bool list,
                  const Warning& warn, unsigned angle) {
    const auto pl = read_playlist(path,angle);
    std::cout << utf8(path.filename()) << "  " << bd_timestamp(pl.duration) << "  "
              << pl.items.size() << " PlayItems\n";
    if (pl.angles > 1) std::cout << "Angle " << angle << " of " << pl.angles << '\n';
    if (pl.has_auxiliary) std::cout << "Primary tracks only (subpaths and auxiliary streams omitted)\n";
    const bool damaged = check && check_playlist(pl, std::cout, std::cerr);
    if (check && !list && !automatic && requests.empty()) return damaged;
    std::vector<Track> tracks;
    if (!pl.chapters.empty())
        tracks.push_back({{}, {'c', "Chapters", ".txt"}, 1, 1, std::to_string(pl.chapters.size())});
    std::map<char, unsigned> counts;
    for (const auto& bt : pl.tracks) {
        const auto& info = bt.info;
        const auto format = bd_format(info);
        tracks.push_back({info, format, unsigned(tracks.size() + 1), ++counts[format.kind]});
        tracks.back().primary_video_slot = bt.group == 0 && bt.slot == 0;
    }
    if (!automatic && requests.empty()) {
        for (const auto& it : pl.items)
            std::cout << "  " << it.clip << ".m2ts [" << bd_timestamp(it.in) << ", " << bd_timestamp(it.out)
                      << ") STC " << unsigned(it.stc) << " connection " << unsigned(it.connection) << '\n';
        if (!pl.extraction_limitation().empty()) std::cout << "Unsupported media extraction: " << pl.extraction_limitation() << '\n';
        // STN gives the playlist order and languages. Probe only the first clip for codec headers.
        try {
            const auto clip = resolve_clip(path, pl.items.front());
            TransportOptions probe_options;
            probe_options.disc_clip = true;
            const auto sample = scan_catalog(InputFiles(clip.stream,uint64_t(clip.first_packet)*192,uint64_t(clip.end_packet)*192), probe_options, {}, [](const auto&){});
            for (auto& t : tracks) {
                if (t.format.kind == 'c' || pl.tracks[t.absolute-1-unsigned(!pl.chapters.empty())].runs.front().first_item) continue;
                auto match = std::find_if(sample.tracks.begin(), sample.tracks.end(), [&](const Track& p) {
                    return p.info.pid == t.info.pid && p.info.type == t.info.type;
                });
                if (match != sample.tracks.end()) t.properties = match->properties;
            }
        } catch (const std::runtime_error& e) {
            std::cerr << "Clip properties unavailable: " << e.what() << '\n';
        }
        list_tracks(tracks);
        for (size_t i=0; i<pl.tracks.size(); ++i) {
            const auto& runs = pl.tracks[i].runs;
            if (runs.size()==1 && runs.front().positions.size()==pl.items.size()) continue;
            std::cout << "Track " << i+1+unsigned(!pl.chapters.empty()) << " PlayItems:";
            for (const auto& r : runs) std::cout << ' ' << r.first_item+1 << '-' << r.first_item+r.positions.size();
            std::cout << '\n';
        }
        return damaged;
    }
    auto plans = plan_outputs(path, tracks, std::move(requests), automatic, true);
    Outputs outputs;
    std::vector<BdSelection> selected;
    bool audio = false;
    const auto* first_media = tracks.data() + (pl.chapters.empty() ? 0 : 1);
    for (const auto& p : plans) {
        auto open = [&](const fs::path& dest) -> Output& {
            if (same_path(path,dest) || fs::is_directory(dest)) throw std::runtime_error("Invalid output destination: " + utf8(dest));
            for (const auto& o : outputs)
                if (same_path(o->path,dest)) throw std::runtime_error("Duplicate output: " + utf8(dest));
            return *outputs.emplace_back(std::make_unique<Output>(dest,*p.track,p.ext,warn));
        };
        if (p.track->format.kind == 'c') {
            const auto chapters = bd_chapter_text(pl);
            open(p.path).writer.write({reinterpret_cast<const uint8_t*>(chapters.data()), chapters.size()});
        } else {
            const auto& runs = pl.tracks[p.track-first_media].runs;
            for (size_t i=0; i<runs.size(); ++i) {
                auto dest = p.path;
                if (runs.size()>1) {
                    const auto tag = std::string(i<9 ? ".part0" : ".part") + std::to_string(i+1);
                    dest = dest.parent_path()/path_from_utf8(utf8(dest.stem()) + tag + utf8(dest.extension()));
                }
                selected.push_back({&runs[i],p.track->format.kind,&open(dest).writer});
            }
            audio |= p.track->format.kind == 'a';
        }
    }
    if (audio) std::cout << "Playlist audio uses native frame timing\n";
    if (!selected.empty()) demux_playlist(pl, selected, warn);
    publish_outputs(outputs, automatic, warn, path);
    return damaged;
}

// A separate '+' takes literal member paths, including names that contain '+'.
std::vector<fs::path> input_parts(const std::vector<std::string>& args, size_t& next) {
    std::vector<fs::path> parts{path_from_utf8(args.front())};
    next = 1;
    if (next < args.size() && args[next] == "+") {
        while (next < args.size() && args[next] == "+") {
            if (++next == args.size() || args[next].empty() || args[next] == "+")
                throw std::runtime_error("Missing input member after '+'");
            parts.push_back(path_from_utf8(args[next++]));
        }
        return parts;
    }
    const auto& expression = args.front();
    std::error_code ec;
    if (expression.find('+') == expression.npos || fs::exists(parts.front(), ec)) return parts;
    parts.clear();
    for (size_t begin = 0;;) {
        const auto end = expression.find('+', begin);
        const auto member = expression.substr(begin, end - begin);
        if (member.empty()) throw std::runtime_error("Missing input member in '+' expression");
        parts.push_back(path_from_utf8(member));
        if (end == expression.npos) break;
        begin = end + 1;
    }
    return parts;
}

bool is_raw_destination(const InputFiles& files, const std::string& arg) {
    const auto colon = arg.find(':');
    if (colon == arg.npos) return true;
    try { parse_request(arg.substr(0, colon), {}); }
    catch (const std::runtime_error&) { return true; }
    // On Windows, a:name can be either a drive-relative path or a compact audio selector.
    if (path_from_utf8(arg).has_root_name()) {
        InputReader input(files);
        std::array<uint8_t, 16> bytes;
        return raw_sync(Bytes(bytes).first(input.read(bytes)));
    }
    return false;
}

int run(const std::vector<std::string>& args) {
    TransportOptions options;
    bool flags = true, automatic = false, list = false, check = false;
    bool analyze = false, keep = false, split = true;
    std::optional<uint64_t> scan_limit;
    std::optional<unsigned> video, audio, angle;
    std::vector<std::string> positional;
    for (size_t i = 1; i < args.size(); ++i) {
        const auto& arg = args[i];
        if (!flags || !arg.starts_with('-')) positional.push_back(arg);
        else if (arg == "--") flags = false;
        else if (arg == "-h" || arg == "--help") { std::cout << help; return 0; }
        else if (arg == "--list") list = true;
        else if (arg == "--scan") {
            if (i + 1 < args.size() && is_scan_size_token(args[i + 1])) scan_limit = parse_scan_size(args[++i]);
            else scan_limit = UINT64_MAX;
        }
        else if (arg.starts_with("--scan=")) scan_limit = parse_scan_size(arg.substr(7));
        else if (arg == "--check") check = true;
        else if (arg == "--analyze-delay") analyze = true;
        else if (arg == "--keep-delay") keep = true;
        else if (arg == "--no-split-on-config-change") split = false;
        else if (arg == "--angle" || arg.starts_with("--angle=")) {
            if (arg == "--angle" && ++i == args.size()) throw std::runtime_error("Missing --angle value");
            angle = number(arg == "--angle" ? args[i] : arg.substr(8),255);
            if (!*angle) throw std::runtime_error("Angle numbering starts at 1");
        }
        else if (arg == "--video" || arg.starts_with("--video=") || arg == "--audio" || arg.starts_with("--audio=")) {
            auto& selected = arg.starts_with("--video") ? video : audio;
            const auto eq = arg.find('=');
            if (eq == arg.npos && ++i == args.size()) throw std::runtime_error("Missing track number for " + arg);
            selected = number(eq == arg.npos ? args[i] : arg.substr(eq + 1), std::numeric_limits<unsigned>::max());
            if (!*selected) throw std::runtime_error("Track numbering starts at 1");
        }
        else if (arg == "--demux") automatic = true;
        else if (arg == "--service" || arg.starts_with("--service=")) {
            if (arg == "--service" && ++i == args.size()) throw std::runtime_error("Missing --service value");
            options.service = static_cast<uint16_t>(number(arg == "--service" ? args[i] : arg.substr(10), 65535));
        } else throw std::runtime_error("Unknown option: " + arg);
    }
    if (positional.empty()) { std::cout << help; return 1; }
    size_t first_selector;
    auto members = input_parts(positional, first_selector);
    auto& input = members.front();
    const bool disc = members.size() == 1 && fs::is_directory(input);
    const bool playlist = members.size() == 1 && (disc || is_mpls(input));
    const bool scan = scan_limit.has_value();
    if (scan && (playlist || list))
        throw std::runtime_error("--scan cannot be combined with --list or Blu-ray playlist input");
    if (angle && (!playlist || (disc && positional.size()==1))) throw std::runtime_error("--angle requires a selected Blu-ray title");
    if (playlist && (options.service || analyze || keep || video || audio))
        throw std::runtime_error("Service and delay options require a transport stream file");
    if (disc) {
        bool skipped = false;
        auto titles = disc_titles(input, [&](const std::string& message) {
            skipped = true;
            std::cerr << warning_label << ' ' << message << '\n';
        });
        if (positional.size() == 1 && !automatic && !check) {
            for (size_t i = 0; i < titles.size(); ++i) {
                const auto& t = titles[i];
                std::cout << i + 1 << ") " << utf8(t.path.filename()) << "  " << bd_timestamp(t.duration)
                          << "  " << t.items << " PlayItems";
                if (t.has_auxiliary) std::cout << "  (primary tracks only)";
                if (!t.limitation.empty()) std::cout << "  (" << t.limitation << ")";
                std::cout << '\n';
            }
            return skipped ? 2 : 0;
        }
        if (positional.size() < 2 || !positional[1].ends_with(')'))
            throw std::runtime_error("Select a listed title, for example \"1)\"");
        const auto index = number(std::string_view(positional[1]).substr(0, positional[1].size() - 1),
                                  std::numeric_limits<unsigned>::max());
        if (!index || index > titles.size()) throw std::runtime_error("Title number outside listing");
        input = titles[index - 1].path;
        first_selector = 2;
    }
    const InputFiles files(std::move(members));
    if (files.joined() && positional.size() == first_selector + 1 && is_raw_destination(files, positional.back())) {
        if (automatic || list || scan || check || analyze || keep || !split || video || audio || options.service)
            throw std::runtime_error("Raw audio join takes input parts and an output path without track or transport options");
        const auto path = path_from_utf8(positional.back());
        const auto ext = output_extension(path);
        if (ext != ".aac" && ext != ".loas" && ext != ".ac3" && ext != ".dts")
            throw std::runtime_error("Unsupported raw join output extension: " +
                (ext.empty() ? "(none)" : ext) + ". Supported extensions: .aac .loas .ac3 .dts");
        if (files.contains(path) || fs::is_directory(path))
            throw std::runtime_error("Invalid output destination: " + utf8(path));
        OutputFile output(path);
        const auto bytes = join_raw(files, ext, output.stream);
        output.commit();
        std::cout << utf8(path) << " (" << bytes << " bytes)\n";
        return 0;
    }
    std::vector<Request> requests;
    for (size_t i = first_selector; i < positional.size(); ++i) {
        const auto& arg = positional[i];
        const auto colon = arg.find(':');
        if (colon == arg.npos) throw std::runtime_error("Expected track selector: " + arg);
        std::string path = arg.substr(colon + 1);
        if (path.empty()) {
            if (++i == positional.size()) throw std::runtime_error("Missing output for " + arg);
            path = positional[i];
        }
        requests.push_back(parse_request(arg.substr(0, colon), path_from_utf8(path)));
    }
    if ((automatic && list) || (!requests.empty() && (automatic || list)))
        throw std::runtime_error("Choose one of --list, --demux, or explicit outputs");

    unsigned warnings = 0;
    Warning warn = [&](const std::string& message) {
        if (++warnings <= 16) std::cerr << warning_label << ' ' << message << '\n';
        else if (warnings == 17) std::cerr << warning_label << " further messages suppressed\n";
    };
    if (playlist) {
        const bool damaged = run_playlist(files.first(), std::move(requests), automatic, check, list, warn,angle.value_or(1));
        return damaged || warnings ? 2 : 0;
    }
    const bool extracting = automatic || !requests.empty();
    if (analyze && (extracting || list)) throw std::runtime_error("--analyze-delay is a standalone analysis");
    if (!analyze && audio) throw std::runtime_error("--audio requires --analyze-delay");
    if (!extracting && (keep || (!analyze && video))) throw std::runtime_error("Expected audio output");
    bool damaged = false;
    if (check) {
        StreamCheck report(std::cerr, {}, &files);
        auto checking = options;
        checking.check = &report;
        Demuxer reader(checking, warn, {});
        reader.read(files);
        damaged = report.summary(std::cout);
        if (!extracting && !list && !scan && !analyze) return damaged ? 2 : 0;
    }
    const bool wants_private = std::any_of(requests.begin(), requests.end(),
                                           [](const Request& r) { return r.kind == 's'; });
    ScanOptions scan_options;
    if (scan_limit) {
        scan_options.max_bytes = *scan_limit;
        scan_options.timeout.reset();
        scan_options.stop_when_ready = false;
        scan_options.list_parts = !extracting && !analyze;
    }
    scan_options.wait_private = wants_private;
    const uint64_t delay_probe_bytes = scan_limit && *scan_limit != UINT64_MAX ? *scan_limit : 16 * 1024 * 1024;
    const Catalog catalog = scan_catalog(files, options, scan_options, extracting ? Warning([](const std::string&) {}) : warn);
    std::cout << catalog.format << " service " << catalog.service << '\n';
    options.initial_ts_av = catalog.initial_ts_av;
    if (analyze) {
        std::set<unsigned> wanted;
        for (const auto& t : catalog.tracks)
            if (t.format.kind == 'a' && (!audio || *audio == t.absolute)) wanted.insert(t.absolute);
        if (wanted.empty()) throw std::runtime_error("No matching audio track for analysis");
        return print_delays(measure(files, options, catalog, video, wanted, delay_probe_bytes)) ? (damaged ? 2 : 0) : 3;
    }
    if (!extracting) {
        if (catalog.services.size() > 1) {
            std::cout << "Available services:";
            for (auto service : catalog.services) std::cout << ' ' << service;
            std::cout << '\n';
        }
        list_tracks(catalog.tracks, scan, !scan);
        if (scan_options.max_bytes != UINT64_MAX)
            std::cout << "Probe: " << catalog.bytes_read << " bytes read. Use --scan=SIZE or --scan=-1 for more.\n";
        if (warnings) std::cerr << warnings << " reader warning(s)\n";
        return damaged ? 2 : 0;
    }
    const auto missing_hint = scan_options.max_bytes != UINT64_MAX
        ? std::optional<uint64_t>(scan_options.max_bytes) : std::nullopt;
    auto plans = plan_outputs(files, catalog.tracks, std::move(requests), automatic, false, missing_hint);
    std::set<unsigned> wanted;
    bool has_audio = false;
    const bool supported_video = std::any_of(catalog.tracks.begin(), catalog.tracks.end(), [&](const Track& t) {
        return (!video || *video == t.absolute) && (t.info.type == 2 || t.info.type == 0x24);
    });
    for (auto& p : plans) {
        const auto& t = *p.track;
        if (t.format.kind != 'a') continue;
        has_audio = true;
        if (keep || video || (catalog.format != "MMTS" && supported_video && (t.info.type == 15 || t.info.type == 0x11)))
            wanted.insert(t.absolute);
        else std::cerr << "Track " << t.absolute << ": native audio, delay compensation unavailable for this pair\n";
    }
    if ((keep || video) && !has_audio) throw std::runtime_error("Expected an audio output");
    Delays delays;
    if (!wanted.empty()) {
        delays = measure(files, options, catalog, video, wanted, delay_probe_bytes);
        if (!print_delays(delays)) return 3;
    }
    Outputs outputs;
    for (auto& p : plans) {
        const auto it = delays.find(p.track->absolute);
        if (keep && it != delays.end()) p.path = delay_filename(p.path, delay_ms(*it->second.value));
        if (files.contains(p.path) || fs::is_directory(p.path))
            throw std::runtime_error("Invalid final output: " + utf8(p.path));
        for (const auto& o : outputs)
            if (same_path(o->path, p.path)) throw std::runtime_error("Duplicate output: " + utf8(p.path));
        auto o = std::make_unique<Output>(p.path, *p.track, p.ext, warn, split);
        if (keep && it != delays.end()) o->keep_video_pts = it->second.video_pts;
        if (it != delays.end() && !keep && video && catalog.format == "MMTS")
            std::cout << "Track " << p.track->absolute << ": using native MMTS audio timing\n";
        if (it != delays.end() && catalog.format != "MMTS") {
            const auto& d = it->second;
            if (p.track->info.type == 0x11) {
                if (!keep) std::cout << "Track " << p.track->absolute << ": using native LOAS/LATM audio timing\n";
            } else {
                const double frame_us = 1000000.0 * d.header.samples / d.header.rate;
                const int64_t frames = keep ? 0 : std::llround(*d.value / frame_us);
                o->writer.adjust_adts(d.header, d.leading_bytes, frames);
                if (!keep) std::cout << "Track " << p.track->absolute << ": " << frames
                    << " AAC frames planned, residual " << delay_ms(*d.value - std::llround(frames * frame_us)) << " ms\n";
            }
        }
        outputs.push_back(std::move(o));
    }
    extract_media(files, options, outputs, warn);
    for (const auto& o : outputs) {
        if (!o->keep_video_pts) continue;
        for (size_t i = 1; i < o->parts.size(); ++i) {
            const auto& part = o->parts[i];
            if (!o->writer.part_pts(part.source_part) || part.clock_segment != o->parts.front().clock_segment) {
                std::cerr << "Cannot mark delay for part " << i + 1 << " of " << utf8(o->path)
                          << ": no source PTS on the reference video clock\n";
                return 3;
            }
        }
    }
    publish_outputs(outputs, automatic, warn, files);
    if (warnings) std::cerr << warnings << " reader/writer warning(s)\n";
    return warnings || damaged ? 2 : 0;
}
}

TS_TOOLS_MAIN(run)
