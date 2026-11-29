#pragma once
#include "transport.hpp"
#include <iosfwd>
#include <string_view>

namespace ts_tools {
enum class Framing { pes, nal_lengths, latm_element, loas, mmt_sample };
struct Format {
    char kind;
    std::string_view name, suffix;
    Framing framing = Framing::pes;
};
Format identify(const StreamInfo& info);
struct AdtsHeader {
    unsigned length, rate, channels, samples, profile;
};
std::optional<AdtsHeader> adts_header(Bytes data);
std::string stream_properties(const StreamInfo& info, Bytes data);
std::vector<std::string_view> suffixes(Format format);
std::string conversion_error(Format format, std::string_view suffix);

class ElementaryWriter {
public:
    ElementaryWriter(Format format, std::string suffix, std::ostream& out, Warning warning);
    void write(Bytes unit);
    void finish();
    void reset();
    uint64_t bytes_written() const { return bytes_; }
private:
    struct AudioConfig { unsigned object_type, frequency, channels; };
    Format format_;
    std::string suffix_;
    std::ostream& out_;
    Warning warning_;
    std::optional<AudioConfig> config_;
    bool missing_config_reported_ = false;
    uint64_t bytes_ = 0;
    std::vector<uint8_t> pending_loas_;
    bool loas_synced_ = false;
    void put(Bytes data);
    void write_nals(Bytes sample);
    void write_latm(Bytes sample);
    void convert_loas(Bytes pes);
};
}
