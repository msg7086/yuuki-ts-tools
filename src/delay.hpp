#pragma once
#include "elementary.hpp"

namespace ts_tools {
struct AudioDelay {
    std::optional<Time> value;
    Time audio_pts = 0, video_pts = 0;
    uint64_t audio_offset = 0, video_offset = 0;
    size_t leading_bytes = 0;
    AdtsHeader header{};
    std::string reason;
};

// Analyze the same PMT routing and complete PES boundaries as extraction.
std::map<uint16_t, AudioDelay> analyze_delays(const InputFiles& input,
    const TransportOptions& options, const StreamInfo& video, const std::vector<StreamInfo>& audio,
    uint64_t probe_bytes = 16 * 1024 * 1024);
int64_t delay_ms(Time delay);
}
