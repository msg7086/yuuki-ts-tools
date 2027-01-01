#pragma once
#include "elementary.hpp"
#include <chrono>
#include <optional>

namespace ts_tools {
struct Track {
    StreamInfo info;
    Format format;
    unsigned absolute, by_type;
    std::string properties = {};
    unsigned audio_parts = 0;
    bool primary_video_slot = false;
};
bool same_track(const StreamInfo& a, const StreamInfo& b);

struct Catalog {
    std::vector<Track> tracks;
    std::string_view format;
    uint16_t service;
    std::vector<StreamInfo> initial_ts_av;
    std::set<uint16_t> services;
    uint64_t bytes_read;
};
struct ScanOptions {
    uint64_t max_bytes = 16 * 1024 * 1024;
    std::optional<std::chrono::milliseconds> timeout = std::chrono::seconds(1);
    bool list_parts = false;
    bool wait_private = false;
    bool stop_when_ready = true;
};
Catalog scan_catalog(const InputFiles& input, TransportOptions options, const ScanOptions& scan, const Warning& warn);
}
