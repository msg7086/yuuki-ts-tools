#pragma once

#include "transport.hpp"

namespace ts_tools {
struct BdItem {
    std::string clip;
    uint8_t stc, connection;
    uint32_t in, out; // Clock ticks at 45 kHz in this clip.
    std::vector<StreamInfo> streams; // Primary STN slots, in playlist order.
};
struct BdPlaylist {
    std::filesystem::path path;
    std::vector<BdItem> items;
    std::vector<uint64_t> chapters;
    uint64_t duration = 0;
    std::string limitation;
    std::string timeline_limitation;
};
struct BdTitle {
    std::filesystem::path path;
    uint64_t duration;
    size_t items;
    std::string limitation;
};
bool is_mpls(const std::filesystem::path& path);
BdPlaylist read_playlist(const std::filesystem::path& path);
std::vector<BdTitle> disc_titles(const std::filesystem::path& input, const Warning& warn);
std::string bd_timestamp(uint64_t ticks);
std::string bd_chapter_text(const BdPlaylist& playlist);
}
