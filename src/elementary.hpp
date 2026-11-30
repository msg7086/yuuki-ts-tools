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
uint64_t join_adts(const InputFiles& files, std::ostream& out);
std::string stream_properties(const StreamInfo& info, Bytes data);
std::vector<std::string_view> suffixes(Format format);
std::string conversion_error(Format format, std::string_view suffix);

class ElementaryWriter {
public:
    ElementaryWriter(Format format, std::string suffix, std::ostream& out, Warning warning);
    void write(Bytes unit);
    void write_bd_pgs(Bytes unit, const PacketTime& time, int64_t clip_midpoint, int64_t title_origin);
    void finish();
    void reset();
    void adjust_adts(AdtsHeader header, size_t leading_bytes, int64_t frames);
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
    std::optional<AdtsHeader> adts_;
    size_t leading_bytes_ = 0;
    int64_t edit_frames_ = 0;
    bool first_adts_ = true, recover_adts_ = false;
    std::vector<uint8_t> pending_adts_;
    std::array<uint8_t, 13> sup_header_{};
    size_t pgs_prefix_ = 0, pgs_remaining_ = 0;
    void write_adts(Bytes data);
    bool loas_synced_ = false;
    void put(Bytes data);
    void write_nals(Bytes sample);
    void write_latm(Bytes sample);
    void convert_loas(Bytes pes);
};
}
