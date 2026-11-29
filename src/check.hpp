#pragma once
#include "transport.hpp"
#include <ostream>

namespace ts_tools {
class StreamCheck {
public:
    explicit StreamCheck(std::ostream& log) : log_(log) {}
    void packet(Demuxer& reader, Bytes packet, uint64_t offset);
    void reset();
    void event(const char* name, uint64_t offset, int pid = -1, bool error = true);
    bool summary(std::ostream& out) const;
private:
    struct State {
        int cc = -1;
        bool repeated = false;
        std::array<uint8_t, 188> last{};
    };
    std::map<uint16_t, State> pids_;
    std::map<std::string, uint64_t> counts_;
    uint64_t errors_ = 0;
    std::ostream& log_;
};
}
