#include "subtitles.hpp"
#include "cli_io.hpp"

#include <chrono>
#include <iostream>
#include <iomanip>
#include <memory>
#include <stdexcept>
namespace fs = std::filesystem;
using namespace ts_tools;
namespace {
const char* help = R"(ts2ass - TS/M2TS/MMTS broadcast captions to ASS

Usage: ts2ass [options] input.ts [input2.m2ts input3.mmts ...]

Common options:
  -f, --formatting              Preserve text positions, colours and sizes (TTML/B24)
  -k, --keep-ttml               Keep TTML document timestamps without shifting
                                Default: align each TTML sequence to packet time
  -o, --output PATH             Output ASS path (single input only)
  --font NAME                   ASS font (default: MS UI Gothic)
  -h, --help                    Show this help and exit
  --                            End options; remaining arguments are filenames

Input, track and timing options:
  --service NUMBER              Program/service ID (default: first program)
  --pid NUMBER                  Caption PID / MMTP packet ID (decimal or 0x hex)
  --language 1|2                B24 language selection (default: 1)
  --format auto|ts|m2ts|mmts    Input packet format (default: auto)
  --b24-time program|source     Subtract first program AV PTS (default), or keep PTS
  --eof-hold-ms NUMBER          Final caption duration if unknown (default: 5000 ms)

Diagnostics:
  --list                        List streams/caption types; do not write ASS
  --trace PATH                  Export packet/caption timing CSV (single input only)

Output and batch behaviour:
  Each input creates <basename>.kingyubi.ass in its own directory by default.
  Existing output files are replaced. -o/--output and --trace require one input.
  Inputs are processed sequentially; other options apply to all inputs.
  Wildcards must be expanded by the shell.

Each input is scanned once. No FFmpeg runtime is needed. MMTS accepts MMT/TLV
recordings with uncompressed TTML. Full broadcast graphics rendering is not implemented.
)";

void convert(const fs::path& input, fs::path output, const fs::path& trace,
             const TransportOptions& transport, const SubtitleOptions& subtitles) {
    std::cout << "[Source] " << utf8(input) << '\n';
    if (!fs::is_regular_file(input)) throw std::runtime_error("Input is not a regular file: " + utf8(input));
    if (output.empty()) {
        output = input;
        auto extension = utf8(input.extension());
        for (char& c : extension)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (extension == ".ts" || extension == ".m2ts" || extension == ".mmts") output.replace_extension();
        output += ".kingyubi.ass";
    }
    if (!subtitles.list) std::cout << "[Target] " << utf8(output) << '\n';
    if (!subtitles.list && same_path(input, output)) throw std::runtime_error("Input and output must be different files");
    if (!trace.empty() && (same_path(trace, input) || same_path(trace, output)))
        throw std::runtime_error("Trace must be separate from input and output");

    uint64_t warnings = 0;
    bool progress_line = false;
    std::optional<Time> last_time;
    auto last_print = std::chrono::steady_clock::time_point{};
    auto newline = [&] { if (progress_line) { std::cout << '\n'; progress_line = false; } };
    auto progress = [&](Time time, bool force = false) {
        last_time = time;
        const auto now = std::chrono::steady_clock::now();
        if (!force && now - last_print < std::chrono::milliseconds(250)) return;
        const auto cs = time / 10000;
        std::cout << '\r' << cs / 360000 << ':' << std::setfill('0') << std::setw(2) << (cs / 6000) % 60
                  << ':' << std::setw(2) << (cs / 100) % 60 << '.' << std::setw(2) << cs % 100
                  << "     \r" << std::flush;
        progress_line = true; last_print = now;
    };
    auto notice = [&](const std::string& message) { newline(); std::cout << message << '\n' << std::flush; };
    Warning warn = [&](const std::string& message) {
        if (++warnings <= 12) { newline(); std::cerr << warning_label << ' ' << message << '\n'; }
        else if (warnings == 13) { newline(); std::cerr << warning_label << " further messages suppressed; total reported at end\n"; }
    };
    std::unique_ptr<OutputFile> ass_file, trace_file;
    if (!subtitles.list) ass_file = std::make_unique<OutputFile>(output);
    if (!trace.empty()) trace_file = std::make_unique<OutputFile>(trace);
    Subtitles converter(subtitles, warn, ass_file ? &ass_file->stream : nullptr,
                        trace_file ? &trace_file->stream : nullptr, notice, [&](Time time) { progress(time); });
    Demuxer demux(transport, warn, [&](const CaptionPacket& packet) { converter.consume(packet); });
    const auto start = std::chrono::steady_clock::now();
    try {
        demux.read(input);
        converter.finish(demux.end_time(), demux.origin(), demux.segment());
    } catch (...) { newline(); throw; }
    if (last_time) progress(*last_time, true);
    newline();
    if (trace_file) trace_file->commit();
    if (ass_file) ass_file->commit();
    if (subtitles.list) {
        std::cout << "[ Info ] Program: " << (demux.service() ? std::to_string(*demux.service()) : "unknown")
                  << (demux.packet_size() == -1 ? ", format: MMTS/TLV" : ", packet size: " + std::to_string(demux.packet_size())) << '\n';
        for (const auto& stream : demux.streams()) {
            std::cout << "[Track#] PID 0x" << std::hex << stream.pid;
            if (stream.asset_type.empty()) std::cout << " type 0x" << unsigned(stream.type);
            else std::cout << " asset " << stream.asset_type;
            std::cout << std::dec;
            const auto found = converter.tracks().find(stream.pid);
            if (found != converter.tracks().end()) std::cout << " " << found->second;
            std::cout << '\n';
        }
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::cout << "[ Info ] Read " << demux.bytes_read() << " bytes, " << demux.packets_read() << " packets; "
              << converter.cues_written() << " cues; " << warnings << " warnings; " << seconds << " s\n";
}

int run(const std::vector<std::string>& args) {
    TransportOptions transport;
    SubtitleOptions subtitles;
    std::vector<fs::path> inputs;
    fs::path output, trace;
    bool options = true;
    for (size_t i = 1; i < args.size(); ++i) {
        std::string arg = args[i];
        if (options && arg == "--") { options = false; continue; }
        if (!options || !arg.starts_with('-')) { inputs.push_back(path_from_utf8(arg)); continue; }
        std::optional<std::string> attached;
        if (arg.starts_with("--")) {
            const auto equal = arg.find('=');
            if (equal != arg.npos) { attached = arg.substr(equal + 1); arg.resize(equal); }
        }
        auto value = [&]() -> std::string {
            if (attached) { auto v = *attached; attached.reset(); return v; }
            if (++i == args.size()) throw std::runtime_error("Missing value after " + arg);
            return args[i];
        };
        if (arg == "-h" || arg == "--help") { std::cout << help; return 0; }
        if (arg == "-o" || arg == "--output") output = path_from_utf8(value());
        else if (arg == "--trace") trace = path_from_utf8(value());
        else if (arg == "--service") transport.service = static_cast<uint16_t>(number(value(), 65535));
        else if (arg == "--pid") transport.pid = static_cast<uint16_t>(number(value(), 65535));
        else if (arg == "--language") subtitles.language = number(value(), 2);
        else if (arg == "--eof-hold-ms") subtitles.eof_hold = Time(number(value(), 3600000)) * 1000;
        else if (arg == "--font") subtitles.font = value();
        else if (arg == "--list") subtitles.list = true;
        else if (arg == "-f" || arg == "--formatting") subtitles.formatting = true;
        else if (arg == "-k" || arg == "--keep-ttml") subtitles.ttml_timing = TtmlTiming::original;
        else if (arg == "--format") {
            const auto v = value();
            if (v == "ts") transport.packet_size = 188;
            else if (v == "m2ts") transport.packet_size = 192;
            else if (v == "mmts") transport.packet_size = -1;
            else if (v == "auto") transport.packet_size = 0;
            else throw std::runtime_error("Unknown input format");
        } else if (arg == "--b24-time") {
            const auto v = value();
            if (v == "source") subtitles.source_time = true;
            else if (v == "program") subtitles.source_time = false;
            else throw std::runtime_error("Unknown B24 time mode");
        } else { std::cout << help; return 1; }
        if (attached) { std::cout << help; return 1; }
    }
    if (inputs.empty()) { std::cout << help; return 1; }
    if (subtitles.language < 1) throw std::runtime_error("Language must be 1 or 2");
    if (subtitles.font.empty() || subtitles.font.find_first_of(",\r\n") != std::string::npos)
        throw std::runtime_error("Invalid ASS font name");
    if (subtitles.list && (!output.empty() || !trace.empty())) throw std::runtime_error("--list cannot be combined with output options");
    if (inputs.size() > 1 && (!output.empty() || !trace.empty()))
        throw std::runtime_error("-o and --trace require a single input; batch outputs use each input's basename");
    size_t failed = 0;
    for (const auto& input : inputs) {
        try { convert(input, output, trace, transport, subtitles); }
        catch (const std::exception& e) { ++failed; std::cerr << error_label << ' ' << utf8(input) << ": " << e.what() << '\n'; }
    }
    if (inputs.size() > 1)
        std::cout << "[ Info ] " << inputs.size() - failed << " succeeded, " << failed << " failed\n";
    return failed ? 1 : 0;
}
}

TS_TOOLS_MAIN(run)
