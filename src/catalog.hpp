#pragma once
#include "elementary.hpp"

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
enum class CatalogMode { quick, scan, inventory };
Catalog scan_catalog(const InputFiles& input, TransportOptions options, CatalogMode mode, const Warning& warn);
}
