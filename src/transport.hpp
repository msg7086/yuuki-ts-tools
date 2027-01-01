#pragma once

#include "input_files.hpp"
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <set>
#include <string>
#include <vector>

namespace ts_tools {

using Bytes = std::span<const uint8_t>;
using Time = int64_t; // microseconds
using Warning = std::function<void(const std::string&)>;

struct PacketTime {
    uint64_t offset = 0;
    unsigned segment = 0;
    std::optional<Time> pts, pcr, ats, origin;
    std::optional<Time> av, pcr_origin, ats_origin;
    std::optional<uint64_t> raw_pts90 = {}; // Original 33-bit PES timestamp for disc edit points.
    std::optional<uint64_t> raw_dts90 = {};
    int pes_stream_id_extension = -1; // Extended stream ID from a stream_id 0xfd PES.
    bool use_audio_frame_duration = true; // False when an MMT descriptor supplies the AU intervals.
    bool restart_audio_clock = false;
    // The AU's ordinal in a cut MPU may only be identifiable at the next MPU boundary.
    std::shared_ptr<const std::optional<Time>> deferred_audio_pts = {};
};

struct CaptionPacket {
    uint16_t pid;
    Bytes payload;
    PacketTime time;
    int data_component = -1;
    std::optional<uint32_t> mpu_sequence = {};
    std::optional<Time> ttml_reference = {}; // Absolute MMTS document origin, on the packet clock.
    bool per_mpu_timing = false;
    std::optional<Time> unresolved_ntp_reference = {}; // TMD 2 with no MPU timestamp to date the packet clock.
};

struct StreamInfo {
    uint16_t pid;
    uint8_t type;
    int component_tag = -1;
    int data_component = -1;
    std::string asset_type = {}; // MMTS four-character asset type; empty for TS.
    std::string language = {};
    bool hdmv = false; // Blu-ray playlist or program registration descriptor.
    bool same_component(const StreamInfo& other) const {
        return pid == other.pid && type == other.type && component_tag == other.component_tag &&
               data_component == other.data_component && asset_type == other.asset_type && hdmv == other.hdmv;
    }
};

class StreamCheck;
struct TransportOptions {
    std::optional<uint16_t> service, pid;
    int packet_size = 0; // auto, 188, 192, or -1 for variable-length MMTS/TLV
    StreamCheck* check = nullptr;
    std::vector<StreamInfo> initial_ts_av = {};
    bool disc_clip = false; // An authored clip may end within a repeat of its PAT or PMT.
};

// Each valid program table updates the routing before its payload is delivered.
// Spans passed to these callbacks live only until the callback returns.
struct MmtVideoClock {
    uint32_t mpu;
    std::optional<Time> base;
    std::span<const std::optional<Time>> presentation_offsets;
};
struct ElementaryConsumer {
    std::function<void(const std::vector<StreamInfo>&)> catalog;
    std::function<bool(uint16_t)> selected;
    std::function<void(uint16_t, Bytes)> unit;
    std::function<void(uint16_t)> reset = {};
    std::function<void(uint16_t, Bytes, const PacketTime&)> timed_unit = {};
    std::function<void(uint16_t, Bytes, uint64_t, MmtVideoClock)> video_mfu = {};
};

struct ReadLimits {
    uint64_t bytes = UINT64_MAX;
    std::function<bool()> stop = {}; // Checked between input blocks, after their packets are processed.
    std::function<void(uint64_t)> on_progress = {}; // Called with cumulative bytes read after each block.
};

class Demuxer {
public:
    Demuxer(TransportOptions options, Warning warning,
            std::function<void(const CaptionPacket&)> on_caption, ElementaryConsumer* media = nullptr);
    // Returns true when the reader reached EOF, false when a probe limit stopped it.
    bool read(const InputFiles& files, const ReadLimits& limits = {});
    [[nodiscard]] const std::vector<StreamInfo>& streams() const { return streams_; }
    [[nodiscard]] std::optional<uint16_t> service() const { return service_; }
    [[nodiscard]] std::optional<Time> end_time() const { return end_time_; }
    [[nodiscard]] std::optional<Time> origin() const { return origin_; }
    [[nodiscard]] uint64_t bytes_read() const { return bytes_read_; }
    [[nodiscard]] uint64_t packets_read() const { return packets_read_; }
    [[nodiscard]] int packet_size() const { return packet_size_; }
    [[nodiscard]] unsigned segment() const { return segment_; }
    [[nodiscard]] bool has_pmt() const;
    [[nodiscard]] const std::vector<StreamInfo>& initial_ts_av() const { return initial_ts_av_; }
    [[nodiscard]] const std::set<uint16_t>& services() const { return services_; }
    // Already-buffered payload of a PES still open at a read limit, for header inspection.
    [[nodiscard]] Bytes pending_pes_payload(uint16_t pid) const;

private:
    friend class StreamCheck;
    enum class Kind : uint8_t { skip, section, caption, av, elementary };
    struct Assembly {
        std::vector<uint8_t> data;
        std::optional<size_t> expected;
        PacketTime time;
        int cc = -1;
        std::array<uint8_t, 188> last_packet{};
        bool collecting = false;
        size_t received = 0;
        void clear() { data.clear(); expected.reset(); collecting = false; received = 0; }
    };
    TransportOptions options_;
    Warning warning_;
    std::function<void(const CaptionPacket&)> on_caption_;
    ElementaryConsumer* media_;
    std::array<Kind, 8192> kinds_{};
    std::map<uint16_t, Assembly> assembly_;
    std::vector<StreamInfo> streams_;
    std::optional<uint16_t> service_, pmt_pid_, pcr_pid_;
    std::optional<Time> pcr_, ats_, origin_, end_time_;
    std::optional<Time> av_, pcr_origin_, ats_origin_;
    std::optional<Time> last_pts_; // All PIDs in this program share one PTS wrap epoch.
    uint64_t bytes_read_ = 0, packets_read_ = 0;
    int packet_size_ = 0;
    int pmt_version_ = -1;
    std::vector<StreamInfo> initial_ts_av_;
    std::set<uint16_t> services_;
    bool allow_preroll_ = true, joined_ = false;
    uint32_t pmt_crc_ = 0;
    std::optional<uint16_t> initial_tsid_;
    uint64_t packet_offset_ = 0;
    struct CheckedProgram { uint16_t service; int version = -1; uint32_t crc = 0; std::vector<StreamInfo> streams = {}; };
    std::map<uint16_t, CheckedProgram> checked_pmts_;
    struct PatPart { uint32_t crc; std::vector<std::pair<uint16_t, uint16_t>> entries; };
    std::map<unsigned, PatPart> pat_parts_;
    int pat_version_ = -1;
    uint16_t check_pid_ = 0;
    uint64_t check_offset_ = 0;
    void collect_pat(Bytes section);
    void check_routes();
    unsigned segment_ = 0;
    void packet(Bytes bytes, uint64_t offset, std::optional<uint32_t> ats);
    void section_bytes(uint16_t pid, Assembly& a, Bytes bytes, bool start);
    void section(uint16_t pid, Bytes bytes);
    void pes_bytes(uint16_t pid, Assembly& a, Bytes bytes, bool start, PacketTime time);
    void emit_pes(uint16_t pid, Assembly& a);
    void discontinuity();
    void reset_media(uint16_t pid);
};

std::optional<size_t> find_ttml(Bytes payload, bool require_root = false);
bool is_b24(Bytes payload);
uint32_t mpeg_crc(Bytes bytes);
std::optional<int64_t> decode_pts(Bytes bytes, unsigned prefix);
int64_t unwrap90(uint64_t raw, int64_t reference);
Time unwrap_time(uint64_t raw, uint64_t modulus, uint64_t rate, std::optional<Time> reference);

} // namespace ts_tools
