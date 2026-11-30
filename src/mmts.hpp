#pragma once
#include "transport.hpp"

namespace ts_tools {
constexpr Time short_ntp_period = 65536LL * 1000000;
constexpr Time long_ntp_period = (1LL << 32) * 1000000;
// Place an NTP time (microseconds) in the wrap cycle nearest to a known observation.
Time ntp_near(Time time, Time observation, Time period);
struct MmtsResult {
    std::set<uint16_t> services;
    std::vector<StreamInfo> streams;
    std::optional<uint16_t> service;
    std::optional<Time> origin, end;
    uint64_t bytes = 0, packets = 0;
};

bool probe_mmts(Bytes bytes);
// Continue from the already-read probe block; the input is opened/scanned only once.
MmtsResult read_mmts(InputReader& input, Bytes initial, const TransportOptions& options,
                     Warning warning, std::function<void(const CaptionPacket&)> on_caption,
                     ElementaryConsumer* media, const ReadLimits& limits);
} // namespace ts_tools
