#include "bluray_pcm.hpp"
#include <algorithm>
#include <ostream>
#include <stdexcept>

namespace ts_tools {
namespace {
struct Layout {
    unsigned channels, mask;
    std::array<unsigned, 8> source; // Blu-ray channel index for each WAVE speaker in mask order.
};
constexpr Layout layouts[]{
    {}, {1, 0x4, {0}}, {}, {2, 0x3, {0,1}}, {3, 0x7, {0,1,2}},
    {3, 0x103, {0,1,2}}, {4, 0x107, {0,1,2,3}}, {4, 0x603, {0,1,2,3}},
    {5, 0x607, {0,1,2,3,4}}, {6, 0x60f, {0,1,2,5,3,4}},
    {7, 0x637, {0,1,2,4,5,3,6}}, {8, 0x63f, {0,1,2,7,4,5,3,6}}
};
constexpr size_t header_size = 104;
void little(std::ostream& out, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) { out.put(static_cast<char>(value & 0xff)); value >>= 8; }
}
}

void BlurayPcm::header(std::ostream& out) const {
    const auto& layout = layouts[layout_];
    const unsigned stride = layout.channels * (bits_ / 8);
    const uint64_t riff_size = header_size - 8 + data_bytes_ + (data_bytes_ & 1);
    const bool rf64 = riff_size > UINT32_MAX;
    out.write(rf64 ? "RF64" : "RIFF", 4);
    little(out, rf64 ? UINT32_MAX : riff_size, 4);
    out.write(rf64 ? "WAVEds64" : "WAVEJUNK", 8);
    little(out, 28, 4);
    little(out, rf64 ? riff_size : 0, 8);
    little(out, rf64 ? data_bytes_ : 0, 8);
    little(out, rf64 ? data_bytes_ / stride : 0, 8);
    little(out, 0, 4);
    out.write("fmt ", 4);
    little(out, 40, 4);
    little(out, 0xfffe, 2); // WAVE_FORMAT_EXTENSIBLE preserves the speaker mask.
    little(out, layout.channels, 2);
    little(out, rate_, 4);
    little(out, rate_ * stride, 4);
    little(out, stride, 2);
    little(out, bits_, 2);
    little(out, 22, 2);
    little(out, bits_, 2);
    little(out, layout.mask, 4);
    constexpr char pcm_guid[]{1,0,0,0, 0,0, 0x10,0, char(0x80),0,0,char(0xaa),0,0x38,char(0x9b),0x71};
    out.write(pcm_guid, sizeof(pcm_guid));
    out.write("data", 4);
    little(out, rf64 ? UINT32_MAX : data_bytes_, 4);
}

size_t BlurayPcm::write(std::ostream& out, Bytes pes, const PacketTime& time,
                        std::optional<uint32_t> in, std::optional<uint32_t> end) {
    if (short_tail_) throw std::runtime_error("Short Blu-ray LPCM block before end of stream");
    if (pes.size() < 4)
        throw std::runtime_error("Invalid Blu-ray LPCM payload length");
    const unsigned layout = pes[2] >> 4;
    const unsigned rate_code = pes[2] & 15;
    const unsigned rate = rate_code == 1 ? 48000 : rate_code == 4 ? 96000 : rate_code == 5 ? 192000 : 0;
    const unsigned depth = pes[3] >> 6;
    if (layout >= std::size(layouts) || !layouts[layout].channels || !rate || (depth != 1 && depth != 3))
        throw std::runtime_error("Unsupported Blu-ray LPCM configuration (expected 16- or 24-bit PCM)");
    const unsigned bytes = depth == 1 ? 2 : 3;
    const auto& speakers = layouts[layout];
    const unsigned stride = ((speakers.channels + 1) & ~1u) * bytes; // Odd layouts have one padding channel.
    auto samples = pes.subspan(4);
    const auto nominal = (unsigned(pes[0]) << 8) | pes[1];
    if (samples.empty() || samples.size() > nominal || nominal % stride)
        throw std::runtime_error("Invalid Blu-ray LPCM payload length");
    // The final bounded PES can contain fewer complete samples than the nominal LPCM block.
    short_tail_ = samples.size() < nominal;
    if (samples.size() % stride) throw std::runtime_error("Incomplete Blu-ray LPCM sample");
    const auto frames = samples.size() / stride;
    auto boundary = [&](uint32_t ticks) -> size_t {
        if (!time.raw_pts90) throw std::runtime_error("Missing LPCM timestamp at playlist edit");
        const int64_t edge = int64_t(ticks) * 2;
        const int64_t delta = edge - unwrap90(*time.raw_pts90, edge);
        if (delta <= 0) return 0;
        return std::min<uint64_t>((delta * rate + 89999) / 90000, frames);
    };
    const auto first = in ? boundary(*in) : 0;
    const auto last = end ? boundary(*end) : frames;
    if (first >= last) return 0;
    size_t written = 0;
    if (!layout_) {
        layout_ = layout; rate_ = rate; bits_ = bytes * 8;
        header(out);
        written = header_size;
    } else if (layout_ != layout || rate_ != rate || bits_ != bytes * 8) {
        throw std::runtime_error("Blu-ray LPCM configuration changed within WAV output");
    }
    pcm_.resize((last - first) * speakers.channels * bytes);
    auto dest = pcm_.begin();
    for (size_t frame = first; frame < last; ++frame) {
        for (unsigned channel = 0; channel < speakers.channels; ++channel) {
            const auto sample = samples.subspan(frame * stride + speakers.source[channel] * bytes, bytes);
            dest = std::reverse_copy(sample.begin(), sample.end(), dest);
        }
    }
    out.write(reinterpret_cast<const char*>(pcm_.data()), static_cast<std::streamsize>(pcm_.size()));
    if (!out) throw std::runtime_error("Failed to write Blu-ray LPCM output");
    data_bytes_ += pcm_.size();
    return written + pcm_.size();
}

size_t BlurayPcm::finish(std::ostream& out) {
    if (!layout_) return 0;
    const auto pad = size_t(data_bytes_ & 1);
    if (pad) out.put(0);
    out.seekp(0);
    header(out);
    out.seekp(0, std::ios::end);
    if (!out) throw std::runtime_error("Cannot finalize WAV header");
    return pad;
}
}
