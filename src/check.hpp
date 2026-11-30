#pragma once
#include "transport.hpp"
#include <ostream>
#include <utility>

namespace ts_tools {
class StreamCheck {
public:
    explicit StreamCheck(std::ostream& log, std::string heading = {}, const InputFiles* files = nullptr)
        : log_(log), heading_(std::move(heading)), files_(files) {}
    void packet(Demuxer& reader, Bytes packet, uint64_t offset);
    void reset();
    uint64_t report_from() const { return report_from_; }
    void begin_at(uint64_t offset) { report_from_ = offset; }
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
    uint64_t report_from_ = 0;
    uint64_t errors_ = 0;
    std::ostream& log_;
    std::string heading_;
    const InputFiles* files_;
};
}
