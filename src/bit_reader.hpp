#pragma once
#include "transport.hpp"
#include <algorithm>
#include <stdexcept>

namespace ts_tools {
class Bits {
public:
    Bits(Bytes bytes, const char* error) : bytes_(bytes), error_(error), limit_(bytes.size() * 8) {}
    unsigned get(unsigned count) {
        if (count > 32 || count > remaining()) throw std::runtime_error(error_);
        unsigned value = 0;
        while (count) {
            const unsigned available = 8 - unsigned(pos_ % 8);
            const unsigned take = std::min(count, available);
            value = (value << take) | ((bytes_[pos_ / 8] >> (available - take)) & ((1u << take) - 1));
            pos_ += take;
            count -= take;
        }
        return value;
    }
    void skip(size_t count) {
        if (count > remaining()) throw std::runtime_error(error_);
        pos_ += count;
    }
    unsigned ue(unsigned maximum = UINT32_MAX) {
        unsigned zeros = 0;
        while (!get(1)) {
            if (++zeros > 31) throw std::runtime_error(error_);
        }
        const unsigned value = (1u << zeros) - 1 + get(zeros);
        if (value > maximum) throw std::runtime_error(error_);
        return value;
    }
    // Exclude rbsp_stop_one_bit and its alignment padding from SPS syntax.
    void discard_trailing_bits(unsigned count) {
        if (count > remaining()) throw std::runtime_error(error_);
        limit_ -= count;
    }
    size_t remaining() const { return limit_ - pos_; }
private:
    Bytes bytes_;
    const char* error_;
    size_t limit_, pos_ = 0;
};
}
