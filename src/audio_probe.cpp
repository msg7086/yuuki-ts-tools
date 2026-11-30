#include "audio_probe.hpp"
#include "bit_reader.hpp"
#include <bit>

namespace ts_tools {
namespace {
constexpr unsigned dolby_rates[]{48000,44100,32000};
constexpr unsigned dolby_channels[]{2,1,2,3,3,4,4,5};

std::string describe(unsigned rate, unsigned channels, unsigned lfe, unsigned depth = 0) {
    if (!rate || !channels || channels < lfe) return {};
    auto result = std::to_string(rate) + " Hz, " + std::to_string(channels) + " ch";
    if (lfe) result += " (" + std::to_string(channels - lfe) + "." + std::to_string(lfe) + ")";
    if (depth) result += ", " + std::to_string(depth) + "-bit";
    return result;
}
}
std::optional<AudioHeader> ac3_header(Bytes f) {
    if (f.size() < 8 || f[0] != 11 || f[1] != 119) return {};
    const unsigned version = f[5] >> 3;
    if (version > 10) return {};
    const unsigned code = f[4] & 63, freq = f[4] >> 6;
    constexpr unsigned bitrates[]{32,40,48,56,64,80,96,112,128,160,192,224,256,320,384,448,512,576,640};
    if (code > 37 || freq == 3) return {};
    const unsigned kbps = bitrates[code / 2];
    const unsigned bytes = freq == 0 ? kbps * 4 : freq == 2 ? kbps * 6 : 2 * (320 * kbps / 147 + (code & 1));
    Bits bits(f.subspan(6), "Truncated AC-3 header");
    const unsigned mode = bits.get(3);
    if ((mode & 1) && mode != 1) bits.skip(2);
    if (mode & 4) bits.skip(2);
    if (mode == 2) bits.skip(2);
    const unsigned lfe = bits.get(1);
    return AudioHeader{bytes,dolby_rates[freq] >> (version > 8 ? version-8 : 0),dolby_channels[mode]+lfe,lfe,0,1536,mode,version};
}

std::optional<AudioHeader> dts_core_header(Bytes f) {
    if (f.size() < 14 || f[0] != 0x7f || f[1] != 0xfe || f[2] != 0x80 || f[3] != 1) return {};
    Bits bits(f.subspan(4), "Truncated DTS core header");
    bits.skip(6);
    const bool crc = bits.get(1);
    const unsigned samples = 32 * (1 + bits.get(7)), size = 1 + bits.get(14), mode = bits.get(6);
    constexpr unsigned rates[]{0,8000,16000,32000,0,0,11025,22050,44100,0,0,12000,24000,48000,96000,192000};
    const unsigned rate = rates[bits.get(4)];
    bits.skip(5+5);
    const auto extension_type = bits.get(3);
    const unsigned extension = bits.get(1) ? 1 + extension_type : 0;
    bits.skip(1);
    const unsigned lfe = bits.get(2);
    bits.skip(1);
    if (crc) { if (f.size() < 16) return {}; bits.skip(16); }
    bits.skip(1+4+2);
    constexpr unsigned depths[]{16,16,20,20,0,24,24,0};
    const unsigned depth = depths[bits.get(3)];
    constexpr unsigned channels[]{1,2,2,2,2,3,3,4,4,5,6,6,6,7,8,8};
    if (size < 96 || !rate || mode >= std::size(channels) || lfe == 3) return {};
    return AudioHeader{size,rate,channels[mode]+unsigned(lfe!=0),unsigned(lfe!=0),depth,samples,mode,extension};
}

namespace {
std::string dts_hd(Bytes f) {
    if (f.size() < 12 || f[0]!=0x64 || f[1]!=0x58 || f[2]!=0x20 || f[3]!=0x25) return {};
    Bits pre(f.subspan(5), "Truncated DTS-HD header");
    const unsigned index = pre.get(2);
    const bool wide = pre.get(1);
    const unsigned header = 1 + pre.get(wide ? 12 : 8);
    if (header > f.size() || header <= 5) return {};
    Bits b(f.first(header).subspan(5), "Truncated DTS-HD static fields");
    b.skip(3 + (wide ? 12 : 8));
    const auto frame_bits = wide ? 20u : 16u;
    b.skip(frame_bits);
    if (!b.get(1)) return {};
    b.skip(5);
    if (b.get(1)) b.skip(36);
    if (b.get(3) || b.get(3)) return {}; // Multiple presentations/assets need a presentation selector.
    b.skip(8 * std::popcount(b.get(index+1)));
    if (b.get(1)) {
        b.skip(2);
        const auto mask_width = 4 * (b.get(2)+1);
        const auto masks = b.get(2)+1;
        b.skip(mask_width*masks);
    }
    b.skip(frame_bits); // Single asset length.
    const auto descriptor_bits = 8 * (b.get(9)+1);
    if (descriptor_bits < 12 || descriptor_bits-9 > b.remaining()) return {};
    const auto after_descriptor = b.remaining() - (descriptor_bits-9);
    b.skip(3);
    if (b.get(1)) b.skip(4);
    if (b.get(1)) b.skip(24);
    if (b.get(1)) b.skip(8*(b.get(10)+1));
    const unsigned depth = b.get(5)+1;
    constexpr unsigned rates[]{8000,16000,32000,64000,128000,22050,44100,88200,176400,352800,12000,24000,48000,96000,192000,384000};
    const unsigned rate = rates[b.get(4)], channels = b.get(8)+1;
    unsigned lfe = 0;
    if (b.get(1)) {
        if (channels > 2) b.skip(1);
        if (channels > 6) b.skip(1);
        if (b.get(1)) {
            const auto width = 4*(b.get(2)+1);
            const auto mask = b.get(width);
            lfe = unsigned(bool(mask & 8)) + unsigned(bool(mask & 0x1000));
        }
    }
    if (b.remaining() < after_descriptor) return {};
    return describe(rate,channels,lfe,depth);
}
}

std::string disc_audio_properties(uint8_t type, Bytes f) {
    if (type == 0x80 && f.size() >= 4) {
        constexpr unsigned channels[]{0,1,0,2,3,3,4,4,5,6,7,8,0,0,0,0};
        constexpr unsigned depths[]{0,16,20,24};
        const auto code=f[2]&15, layout=f[2]>>4;
        return describe(code==1 ? 48000 : code==4 ? 96000 : code==5 ? 192000 : 0, channels[layout],
                        layout==9 || layout==11, depths[f[3]>>6]);
    }
    if (type == 0x81) {
        if (auto h=ac3_header(f)) return describe(h->rate,h->channels,h->lfe);
    }
    if (type == 0x82) {
        if (auto h=dts_core_header(f)) return describe(h->rate,h->channels,h->lfe,h->depth) + (h->version ? " (DTS core)" : "");
    }
    if (type == 0x85 || type == 0x86) {
        try { return dts_hd(f); } catch (const std::runtime_error&) { return {}; }
    }
    if (type == 0x83 && f.size() >= 14 && f[4]==0xf8 && f[5]==0x72 && f[6]==0x6f && f[7]==0xba &&
        f[12]==0xb7 && f[13]==0x52) {
        const unsigned code=f[8]>>4;
        if ((code & 7)>2) return {};
        Bits bits(f.subspan(9), "Truncated TrueHD format info");
        bits.skip(4);
        const auto six=bits.get(5);
        bits.skip(2);
        const auto eight=bits.get(13);
        const auto mask=eight ? eight : six;
        constexpr unsigned counts[]{2,1,1,2,2,2,2,1,1,2,2,1,1};
        unsigned channels=0;
        for (unsigned i=0;i<13;++i) if (mask & (1<<i)) channels+=counts[i];
        return describe(((code & 8) ? 44100u : 48000u) << (code & 7),channels,
                        unsigned(bool(mask & 4)) + unsigned(bool(mask & 4096)));
    }
    if (type == 0x84 && f.size() >= 6 && f[0]==11 && f[1]==119 && f[5]>>3>10 && f[5]>>3<=16) {
        const unsigned freq=f[4]>>6, half=(f[4]>>4)&3, mode=(f[4]>>1)&7, lfe=f[4]&1;
        if ((f[2]>>6)==0 && (freq!=3 || half<3))
            return describe(freq==3 ? dolby_rates[half]/2 : dolby_rates[freq],dolby_channels[mode]+lfe,lfe) + " (independent substream)";
    }
    return {};
}
}
