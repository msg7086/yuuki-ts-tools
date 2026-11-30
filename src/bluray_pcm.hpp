#pragma once
#include "transport.hpp"
#include <iosfwd>

namespace ts_tools {
class BlurayPcm {
public:
    // Optional edit points are in the playlist's 45 kHz clock.
    size_t write(std::ostream& out, Bytes pes, const PacketTime& time,
                 std::optional<uint32_t> in, std::optional<uint32_t> end);
    void reset() { short_tail_ = false; }
    size_t finish(std::ostream& out);
private:
    unsigned layout_ = 0, rate_ = 0, bits_ = 0;
    bool short_tail_ = false;
    uint64_t data_bytes_ = 0;
    std::vector<uint8_t> pcm_;
    void header(std::ostream& out) const;
};
}
