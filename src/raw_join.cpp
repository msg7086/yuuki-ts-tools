#include "elementary.hpp"
#include "audio_probe.hpp"
#include <algorithm>
#include <ostream>
#include <stdexcept>

namespace ts_tools {
bool raw_sync(Bytes b) {
    return adts_header(b).has_value() || ac3_header(b).has_value() || dts_core_header(b).has_value() ||
        (b.size() >= 3 && b[0] == 0x56 && (b[1] & 0xe0) == 0xe0) ||
        (b.size() >= 4 && b[0] == 0xfe && b[1] == 0x7f && b[2] == 1 && b[3] == 0x80);
}

uint64_t join_raw(const InputFiles& files, std::string_view ext, std::ostream& out) {
    if (ext == ".aac") return join_adts(files, out);
    InputReader input(files);
    const bool latm = ext == ".loas";
    const size_t header_bytes = latm ? 3 : ext == ".ac3" ? 8 : 16;
    uint64_t pos = 0;
    auto fail = [&](const std::string& why) {
        throw std::runtime_error(why + " at byte " + std::to_string(pos) + files.location(pos));
    };
    ElementaryWriter mux({'a',"LATM",".loas",Framing::latm_element}, ".loas", out, fail);
    mux.split_audio([&](const AacLayout& layout, size_t part) {
        if (part || !layout.rate || !layout.channels) fail("Incompatible or unknown LATM configuration");
        return &out;
    });
    std::optional<AudioHeader> config;
    bool little_endian = false;
    std::vector<uint8_t> frame;
    for (;;) {
        frame.resize(header_bytes);
        const auto got = input.read(frame);
        if (!got && pos) break;
        if (got != header_bytes) fail("Missing or truncated raw audio header");
        unsigned length;
        if (latm) {
            if (frame[0] != 0x56 || (frame[1] & 0xe0) != 0xe0) fail("Expected a LOAS sync word");
            length = 3 + ((frame[1] & 31) << 8) + frame[2];
            if (length == 3) fail("Empty LOAS frame");
        } else {
            auto header = frame;
            const bool swapped = ext == ".dts" && header[0] == 0xfe && header[1] == 0x7f;
            if (swapped)
                for (size_t i = 0; i < header.size(); i += 2) std::swap(header[i],header[i+1]);
            const auto h = ext == ".ac3" ? ac3_header(header) : dts_core_header(header);
            if (!h) fail("Invalid or unsupported " + std::string(ext) + " frame");
            if (config && (config->rate != h->rate || config->mode != h->mode || config->lfe != h->lfe ||
                           config->depth != h->depth || config->version != h->version || swapped != little_endian))
                fail("Incompatible raw audio configuration");
            config = h;
            little_endian = swapped;
            length = h->bytes;
        }
        frame.resize(length);
        auto tail = std::span(frame).subspan(header_bytes);
        if (input.read(tail) != tail.size()) fail("Truncated raw audio frame");
        if (latm) mux.write(Bytes(frame).subspan(3));
        else out.write(reinterpret_cast<const char*>(frame.data()), frame.size());
        if (!out) fail("Failed to write joined audio");
        pos += length;
    }
    if (latm) mux.finish();
    return pos;
}
}
