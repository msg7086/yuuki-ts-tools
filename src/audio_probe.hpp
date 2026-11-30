#pragma once
#include "transport.hpp"

namespace ts_tools {
struct AudioHeader {
    unsigned bytes, rate, channels, lfe, depth, samples, mode, version;
};
std::optional<AudioHeader> ac3_header(Bytes frame);
std::optional<AudioHeader> dts_core_header(Bytes frame);
std::string disc_audio_properties(uint8_t type, Bytes frame);
}
