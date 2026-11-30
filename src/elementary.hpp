#pragma once
#include "transport.hpp"
#include "bluray_pcm.hpp"
#include <deque>
#include <iosfwd>
#include <string_view>
#include <utility>

namespace ts_tools {
enum class Framing { pes, nal_lengths, latm_element, loas, mmt_sample, bd_lpcm, bd_truehd, bd_pgs };
struct Format {
    char kind;
    std::string_view name, suffix;
    Framing framing = Framing::pes;
    bool is_aac() const { return suffix == ".aac" || framing == Framing::loas || framing == Framing::latm_element; }
};
Format identify(const StreamInfo& info);
struct AdtsHeader {
    unsigned length, rate, channels, samples, profile;
};
std::optional<AdtsHeader> adts_header(Bytes data);
bool raw_sync(Bytes bytes);
uint64_t join_raw(const InputFiles& files, std::string_view ext, std::ostream& out);
uint64_t join_adts(const InputFiles& files, std::ostream& out);
std::string stream_properties(const StreamInfo& info, Bytes data);
std::vector<std::string_view> suffixes(Format format);
std::string conversion_error(Format format, std::string_view suffix);

// AAC configuration fields that affect playback. Bitrate and LATM buffer fullness can vary per frame.
struct AacLayout {
    unsigned profile, rate, channels, frame_samples;
    bool mpeg2 = false;
    bool operator==(const AacLayout&) const = default;
};
// The source PTS of a part can become known after its first frame was written.
using AudioPart = std::function<std::ostream*(const AacLayout&, size_t part)>;

class ElementaryWriter {
public:
    ElementaryWriter(Format format, std::string suffix, std::ostream& out, Warning warning);
    ElementaryWriter(Format format, AudioPart observe, Warning warning);
    void write(Bytes unit, const PacketTime& time = {});
    void split_audio(AudioPart select_part) { select_part_ = std::move(select_part); }
    bool selects_dolby_substream(int id) const;
    void write_bd_pgs(Bytes unit, const PacketTime& time, int64_t clip_midpoint, std::optional<int64_t> title_origin);
    void write_bd_pcm(Bytes unit, const PacketTime& time, std::optional<uint32_t> in, std::optional<uint32_t> end);
    void finish();
    void reset();
    void adjust_adts(AdtsHeader header, size_t leading_bytes, int64_t frames);
    uint64_t bytes_written() const { return bytes_; }
    std::optional<Time> part_pts(size_t part) const;
private:
    struct AudioConfig { unsigned object_type, frequency, channels; };
    Format format_;
    std::string suffix_;
    std::ostream* out_;
    BlurayPcm pcm_;
    AudioPart select_part_;
    std::optional<AacLayout> last_layout_, latm_layout_;
    uint64_t input_end_ = 0;
    std::deque<std::pair<uint64_t, Time>> anchors_;
    std::optional<Time> clock_base_;
    int64_t clock_samples_ = 0;
    unsigned clock_rate_ = 0;
    struct PartStart {
        std::optional<Time> pts;
        int64_t sample;
        std::shared_ptr<const std::optional<Time>> deferred = {};
    };
    std::vector<PartStart> part_starts_;
    size_t first_unresolved_ = 0;
    void forget_audio_clock();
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
    void observe_latm(Bytes sample, uint64_t offset);
    void audio_frame(AacLayout layout, uint64_t offset, unsigned samples, bool emit = true);
    void convert_loas(Bytes pes);
};
}
