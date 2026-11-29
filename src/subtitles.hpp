#pragma once
#include "ttml.hpp"
#include <aribcaption/aribcaption.hpp>
#include <ostream>

namespace ts_tools {
enum class TtmlTiming { original, packet };
struct SubtitleOptions {
    TtmlTiming ttml_timing = TtmlTiming::packet;
    bool list = false;
    bool formatting = false;
    bool source_time = false; // B24 only; TTML original always retains its own time.
    unsigned language = 1;
    Time eof_hold = 5000000;
    std::string font = "MS UI Gothic";
};

class Subtitles {
public:
    Subtitles(SubtitleOptions options, Warning warning, std::ostream* output, std::ostream* trace,
              std::function<void(const std::string&)> notice = {}, std::function<void(Time)> progress = {});
    void consume(const CaptionPacket& packet);
    void finish(std::optional<Time> media_end, std::optional<Time> origin, unsigned segment);
    [[nodiscard]] const std::map<uint16_t, std::string>& tracks() const { return tracks_; }
    [[nodiscard]] uint64_t cues_written() const { return cues_written_; }
    [[nodiscard]] std::optional<uint16_t> selected_pid() const { return selected_pid_; }

private:
    SubtitleOptions options_;
    Warning warning_;
    std::function<void(const std::string&)> notice_;
    std::function<void(Time)> progress_;
    std::ostream* output_;
    std::ostream* trace_;
    aribcaption::Context context_;
    aribcaption::Decoder decoder_;
    bool decoder_initialized_ = false;
    std::optional<uint16_t> selected_pid_;
    std::map<uint16_t, std::string> tracks_;
    std::optional<Cue> pending_;
    std::optional<unsigned> segment_;
    bool b24_ = false;
    struct B24Event {
        PacketTime time;
        std::optional<Cue> cue;
    };
    std::vector<B24Event> early_b24_;
    uint64_t cues_written_ = 0;
    std::string last_ttml_;
    std::optional<uint32_t> last_ttml_mpu_;
    std::optional<Time> last_ttml_reference_;
    std::optional<Time> inferred_ntp_epoch_;
    enum class Clock { none, pts, pcr, av, ats };
    Clock ttml_clock_ = Clock::none;
    std::optional<Time> ttml_shift_;
    std::optional<Time> last_document_begin_;
    Time clock_origin_ = 0;
    void select(uint16_t pid, const std::string& codec);
    void align_ttml(const CaptionPacket& packet, const TtmlDocument& doc);
    std::optional<Time> packet_time(const PacketTime& time) const;
    void write(Cue cue);
    void close_pending(Time boundary);
    void consume_ttml(CaptionPacket packet, size_t xml_offset);
    void consume_b24(const CaptionPacket& packet);
    void flush_early_b24(std::optional<Time> origin);
    void emit_b24(B24Event event, Time origin);
    void trace(const CaptionPacket& packet, const std::string& codec, const std::vector<Cue>& cues,
               std::optional<Time> shift = {});
};
} // namespace ts_tools
