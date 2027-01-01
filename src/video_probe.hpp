#pragma once
#include "transport.hpp"

namespace ts_tools {
// Reads an in-band sequence parameter set from successive PES payloads or whole MMTS samples.
class VideoProbe {
public:
    VideoProbe(bool hevc, bool length_prefixed) : hevc_(hevc), length_prefixed_(length_prefixed) {}
    std::string read(Bytes unit);
    std::string finish(bool nal_complete = true);
    void reset();
private:
    bool hevc_, length_prefixed_;
    bool header_next_ = false;
    unsigned zeros_ = 0;
    std::vector<uint8_t> nal_;
    std::string dimensions_, ordinary_frame_;
    std::optional<unsigned> pic_struct_, alt_transfer_;
    bool is_sps(uint8_t header) const;
    bool is_prefix_sei(uint8_t header) const;
    bool ends_timing_search(uint8_t header) const;
    std::string result() const;
    std::string parse(Bytes nal);
};
}
