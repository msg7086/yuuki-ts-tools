#pragma once

#include "transport.hpp"
#include <iosfwd>

namespace ts_tools {
struct BdItem {
    std::string clip;
    uint8_t stc, connection;
    uint32_t in, out; // Clock ticks at 45 kHz in this clip.
    std::vector<StreamInfo> streams; // Primary STN slots, in playlist order.
    std::vector<uint8_t> attributes; // Original group, slot and length-prefixed STN coding attributes.
};
struct BdPlaylist {
    std::filesystem::path path;
    std::vector<BdItem> items;
    std::vector<uint64_t> chapters;
    uint64_t duration = 0;
    std::string limitation;
    std::string timeline_limitation;
    bool has_auxiliary = false; // Subpaths or non-primary STN groups are omitted from media selection.
};
struct BdTitle {
    std::filesystem::path path;
    uint64_t duration;
    size_t items;
    std::string limitation;
    bool has_auxiliary;
};
bool is_mpls(const std::filesystem::path& path);
BdPlaylist read_playlist(const std::filesystem::path& path);
std::vector<BdTitle> disc_titles(const std::filesystem::path& input, const Warning& warn);
std::string bd_timestamp(uint64_t ticks);
std::string bd_chapter_text(const BdPlaylist& playlist);
struct BdClip {
    std::filesystem::path stream, clpi;
    uint32_t start, end;
    uint64_t expected_bytes;
    uint32_t first_packet = 0, end_packet = 0;
};
BdClip resolve_clip(const std::filesystem::path& playlist, const BdItem& item);
std::pair<uint32_t,uint32_t> check_packet_range(const BdClip& clip, const BdItem& item);
class ElementaryWriter;
struct BdSelection {
    size_t slot;
    char kind;
    ElementaryWriter* writer;
};
void demux_playlist(const BdPlaylist& playlist, const std::vector<BdSelection>& selected, const Warning& warn);
bool check_playlist(const BdPlaylist& playlist, std::ostream& out, std::ostream& log);
}
