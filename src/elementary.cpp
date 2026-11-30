#include "elementary.hpp"
#include "bit_reader.hpp"
#include "audio_probe.hpp"
#include <algorithm>
#include <ostream>
#include <stdexcept>
#include <utility>

namespace ts_tools {
static constexpr unsigned aac_rates[]{96000,88200,64000,48000,44100,32000,24000,22050,16000,12000,11025,8000,7350};

std::optional<AdtsHeader> adts_header(Bytes b) {
    if (b.size() < 7 || b[0] != 0xff || (b[1] & 0xf6) != 0xf0) return {};
    const unsigned index = (b[2] >> 2) & 15;
    const unsigned length = ((b[3] & 3u) << 11) | (unsigned(b[4]) << 3) | (b[5] >> 5);
    if (index >= std::size(aac_rates) || length <= ((b[1] & 1) ? 7u : 9u)) return {};
    return AdtsHeader{length, aac_rates[index], ((b[2] & 1u) << 2) | (b[3] >> 6),
                      1024u * (1 + (b[6] & 3)), unsigned(b[2] >> 6) + 1};
}

uint64_t join_adts(const InputFiles& files, std::ostream& out) {
    InputReader input(files);
    std::array<uint8_t, 8191> frame; // The ADTS frame length occupies 13 bits.
    std::optional<AdtsHeader> config;
    bool mpeg2 = false;
    uint64_t offset = 0;
    auto fail = [&](std::string message) {
        return std::runtime_error(message + " at byte " + std::to_string(offset) + files.location(offset));
    };
    for (;;) {
        const auto got = input.read(std::span(frame).first(7));
        if (!got && config) break;
        const auto header = adts_header(Bytes(frame).first(got));
        if (!header) {
            if (!config) throw fail("Unsupported raw input (expected ADTS AAC). Supported output extension: .aac");
            throw fail(got < 7 ? "Truncated ADTS header" : "Invalid ADTS header");
        }
        const bool frame_mpeg2 = (frame[1] & 8) != 0;
        if (!header->channels || header->samples != 1024 || (frame_mpeg2 && header->profile == 4))
            throw fail("Unsupported ADTS configuration (requires explicit channels, one raw data block and a valid profile)");
        if (config && (config->profile != header->profile || config->rate != header->rate ||
                       config->channels != header->channels || mpeg2 != frame_mpeg2)) {
            auto describe = [](const AdtsHeader& h, bool is_mpeg2) {
                return std::string(is_mpeg2 ? "MPEG-2" : "MPEG-4") + " profile " + std::to_string(h.profile) +
                    ", " + std::to_string(h.rate) + " Hz, channel config " + std::to_string(h.channels);
            };
            throw fail("Incompatible ADTS configuration: " + describe(*config, mpeg2) + " -> " + describe(*header, frame_mpeg2));
        }
        if (!config) { config = header; mpeg2 = frame_mpeg2; }
        auto body = std::span(frame).subspan(7, header->length - 7);
        if (input.read(body) != body.size()) throw fail("Truncated ADTS frame");
        out.write(reinterpret_cast<const char*>(frame.data()), header->length);
        if (!out) throw std::runtime_error("Failed to write joined AAC output");
        offset += header->length;
    }
    return offset;
}

std::string stream_properties(const StreamInfo& info, Bytes data) {
    if (info.type == 0x81 || (info.hdmv && info.type >= 0x80 && info.type <= 0x86)) return disc_audio_properties(info.type, data);
    if (info.type == 0x0f) {
        if (auto a = adts_header(data)) {
            auto result = std::to_string(a->rate) + " Hz";
            if (a->channels) result += ", " + std::to_string(a->channels == 7 ? 8 : a->channels) + " ch";
            return result;
        }
    } else if (info.type == 2) {
        static constexpr uint8_t start[]{0, 0, 1, 0xb3};
        auto pos = std::search(data.begin(), data.end(), std::begin(start), std::end(start));
        if (data.end() - pos >= 8) {
            const unsigned width = (pos[4] << 4) | (pos[5] >> 4), height = ((pos[5] & 15) << 8) | pos[6];
            static constexpr const char* rates[]{"", "24000/1001", "24", "25", "30000/1001", "30", "50", "60000/1001", "60"};
            const unsigned rate = pos[7] & 15;
            if (width && height && rate && rate < std::size(rates))
                return std::to_string(width) + "x" + std::to_string(height) + ", base rate " + rates[rate];
        }
    }
    return {};
}

Format identify(const StreamInfo& info) {
    if (!info.asset_type.empty()) {
        const auto& t = info.asset_type;
        if (t == "hev1") return {'v', "HEVC", ".hevc", Framing::nal_lengths};
        if (t == "hvc1") return {'v', "HEVC (out-of-band configuration)", ""};
        if (t == "mp4a") return {'a', "MPEG-4 audio (broadcast LATM)", ".loas", Framing::latm_element};
        if (t == "stpp") return {'s', "TTML subtitle samples", ".bin", Framing::mmt_sample};
        return {'?', "unsupported asset", ""};
    }
    switch (info.type) {
    case 0x80: if (info.hdmv) return {'a', "Blu-ray LPCM", ".wav", Framing::bd_lpcm}; break;
    case 0x82: if (info.hdmv) return {'a', "DTS", ".dts"}; break;
    case 0x85: if (info.hdmv) return {'a', "DTS-HD High Resolution", ".dtshd"}; break;
    case 0x86: if (info.hdmv) return {'a', "DTS-HD Master Audio", ".dtshd"}; break;
    case 0x84: if (info.hdmv) return {'a', "Dolby Digital Plus", ".eac3"}; break;
    case 0x83: if (info.hdmv) return {'a', "Dolby TrueHD + AC-3", ".thd", Framing::bd_truehd}; break;
    case 0xea: if (info.hdmv) return {'v', "VC-1", ".vc1"}; break;
    case 0x01: return {'v', "MPEG-1 video", ".m1v"};
    case 0x02: return {'v', "MPEG-2 video", ".m2v"};
    case 0x1b: return {'v', "AVC", ".h264"};
    case 0x24: return {'v', "HEVC", ".hevc"};
    case 0x03: case 0x04: return {'a', "MPEG audio", ".mpa"};
    case 0x0f: return {'a', "AAC (ADTS)", ".aac"};
    case 0x11: return {'a', "AAC (LOAS/LATM)", ".loas", Framing::loas};
    case 0x81: return {'a', "AC-3", ".ac3"};
    case 0x90:
        if (info.hdmv) return {'s', "Blu-ray PGS", ".pgs", Framing::bd_pgs};
        return {'s', "PGS segment payload", ".pgs"};
    case 0x06:
        if (info.data_component == 0x08 || info.data_component == 0x12)
            return {'s', "ARIB B24", ".b24"};
        if (info.data_component == 0x20) return {'s', "ARIB TTML payload", ".bin"};
    }
    return {'?', "unsupported stream", ""};
}

std::vector<std::string_view> suffixes(Format f) {
    if (f.suffix.empty()) return {};
    std::vector<std::string_view> result{f.suffix};
    if (f.framing == Framing::bd_truehd) { result.push_back(".truehd"); result.push_back(".ac3"); }
    if (f.framing == Framing::bd_pgs && f.suffix == ".pgs") result.push_back(".sup");
    if (f.suffix == ".sup") result.push_back(".pgs");
    if (f.suffix == ".hevc") result.push_back(".h265");
    if (f.suffix == ".h264") result.push_back(".avc");
    if (f.framing == Framing::latm_element || f.framing == Framing::loas) result.push_back(".aac");
    return result;
}

std::string conversion_error(Format f, std::string_view suffix) {
    auto allowed = suffixes(f);
    if (std::find(allowed.begin(), allowed.end(), suffix) != allowed.end()) return {};
    std::string message = "Unsupported conversion: " + std::string(f.name) + " -> " +
                          (suffix.empty() ? "(no extension)" : std::string(suffix)) + ". Supported extensions:";
    if (allowed.empty()) message += " none for this track";
    for (auto ext : allowed) { message += ' '; message += ext; }
    return message;
}

ElementaryWriter::ElementaryWriter(Format format, std::string suffix, std::ostream& out, Warning warning)
    : format_(format), suffix_(std::move(suffix)), out_(&out), warning_(std::move(warning)) {
    if (auto message = conversion_error(format_, suffix_); !message.empty()) throw std::runtime_error(message);
}

ElementaryWriter::ElementaryWriter(Format format, AudioPart observe, Warning warning)
    : format_(format), suffix_(format.suffix), out_(nullptr), select_part_(std::move(observe)),
      warning_(std::move(warning)) {}

void ElementaryWriter::put(Bytes data) {
    if (!out_) return;
    out_->write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!*out_) throw std::runtime_error("Elementary stream write failed");
    bytes_ += data.size();
}

void ElementaryWriter::write_nals(Bytes sample) {
    constexpr uint8_t start[] = {0, 0, 0, 1};
    while (!sample.empty()) {
        if (sample.size() < 4) throw std::runtime_error("Truncated MMT NAL length");
        const size_t length = (uint32_t(sample[0]) << 24) | (uint32_t(sample[1]) << 16) |
                              (uint32_t(sample[2]) << 8) | sample[3];
        sample = sample.subspan(4);
        if (length < 2 || length > sample.size()) throw std::runtime_error("Invalid MMT HEVC NAL size");
        put(start);
        put(sample.first(length));
        sample = sample.subspan(length);
    }
}

void ElementaryWriter::write_latm(Bytes sample) {
    if (sample.empty() || sample.size() > 8191) throw std::runtime_error("Invalid LOAS element size");
    Bits b(sample, "Truncated LATM AudioMuxElement");
    auto unsupported = [&](const char* reason) {
        const char* allowed = format_.framing == Framing::loas ? ".loas" : "none for this profile";
        return std::runtime_error(std::string(reason) + " converting to " + suffix_ + ". Supported extensions: " + allowed);
    };
    if (b.get(1) == 0) {
        if (b.get(1) || !b.get(1) || b.get(6) || b.get(4) || b.get(3))
            throw unsupported("Unsupported LATM multiplex configuration");
        AudioConfig c{b.get(5), b.get(4), b.get(4)};
        if (c.object_type != 2 || c.frequency >= 13 || !c.channels || b.get(3))
            throw unsupported("Unsupported LATM audio configuration (expected AAC-LC)");
        if (c.channels > 7 && suffix_ == ".aac")
            throw std::runtime_error("AAC channel configuration " + std::to_string(c.channels) +
                                     " cannot be represented in ADTS. Supported extensions: .loas");
        if (b.get(3)) throw unsupported("Unsupported LATM frame length type");
        b.get(8); // latmBufferFullness
        if (b.get(1)) throw unsupported("Unsupported LATM other data");
        if (b.get(1)) b.get(8); // crcCheckSum
        config_ = c;
    } else if (!config_) {
        if (!missing_config_reported_) warning_("Leading LATM element skipped before first StreamMuxConfig");
        missing_config_reported_ = true;
        return;
    }
    size_t length = 0;
    unsigned chunk;
    do { chunk = b.get(8); length += chunk; } while (chunk == 255);
    if (!length || length > b.remaining() / 8 || b.remaining() - length * 8 >= 8)
        throw std::runtime_error("Invalid LATM payload length");
    if (suffix_ == ".loas") {
        const uint8_t header[] = {0x56, uint8_t(0xe0 | (sample.size() >> 8)), uint8_t(sample.size())};
        put(header);
        put(sample);
        return;
    }
    const size_t total = 7 + length;
    if (total > 8191) throw std::runtime_error("AAC payload exceeds ADTS frame size");
    const auto& c = *config_;
    const uint8_t header[] = {0xff, 0xf1, uint8_t(((c.object_type - 1) << 6) | (c.frequency << 2) | (c.channels >> 2)),
                              uint8_t((c.channels << 6) | (total >> 11)), uint8_t(total >> 3),
                              uint8_t((total << 5) | 31), 0xfc};
    std::vector<uint8_t> data(length);
    for (auto& byte : data) byte = static_cast<uint8_t>(b.get(8));
    put(header);
    put(data);
}

void ElementaryWriter::forget_audio_clock() {
    anchors_.clear();
    clock_base_.reset();
    clock_samples_ = 0;
    first_unresolved_ = part_starts_.size();
}

std::optional<Time> ElementaryWriter::part_pts(size_t part) const {
    const auto& start = part_starts_.at(part);
    return start.deferred && *start.deferred ? *start.deferred : start.pts;
}

void ElementaryWriter::audio_frame(AacLayout layout, uint64_t offset, unsigned samples, bool emit) {
    if (!select_part_) return;
    // A PES anchor belongs to the first AU starting in the PES. A timed MFU is itself an AU.
    while (!anchors_.empty() && anchors_.front().first <= offset) {
        clock_base_ = anchors_.front().second;
        if (format_.framing == Framing::latm_element && clock_rate_) {
            // A recording can start mid-MPU, before its first signalled presentation time.
            for (size_t i = first_unresolved_; i < part_starts_.size(); ++i) {
                auto& part = part_starts_[i];
                part.pts = *clock_base_ - (clock_samples_ - part.sample) * 1000000 / clock_rate_;
            }
        }
        first_unresolved_ = part_starts_.size();
        clock_samples_ = 0;
        anchors_.pop_front();
    }
    std::optional<Time> start = clock_base_;
    if (start && clock_rate_) *start += clock_samples_ * 1000000 / clock_rate_;
    if (clock_rate_ != layout.rate) {
        first_unresolved_ = part_starts_.size();
        clock_base_ = start;
        clock_samples_ = 0;
        clock_rate_ = layout.rate;
    }
    if (emit && last_layout_ != layout) {
        const size_t index = part_starts_.size();
        part_starts_.push_back({start, clock_samples_});
        if (start) first_unresolved_ = part_starts_.size();
        out_ = select_part_(layout, index);
        last_layout_ = layout;
        if (!layout.channels || !layout.rate)
            warning_("AAC layout is not signalled in a supported frame header; changes within this interval cannot be identified");
    }
    clock_samples_ += samples;
    if (!samples || !layout.rate) {
        clock_base_.reset();
        first_unresolved_ = part_starts_.size();
    }
}

void ElementaryWriter::observe_latm(Bytes sample, uint64_t offset) {
    if (!select_part_ || sample.empty()) return;
    if (!(sample[0] & 0x80)) {
        latm_layout_ = AacLayout{};
        // Single-program, single-layer LATM v0. The ASC channel field is four bits (13 = 22.2).
        if (sample.size() >= 4 && sample[0] == 0x20 && sample[1] == 0) {
            Bits asc(sample.subspan(2), "Truncated LATM AudioMuxElement");
            const unsigned profile = asc.get(5), frequency = asc.get(4), channels = asc.get(4);
            if (profile >= 1 && profile <= 4 && frequency < std::size(aac_rates))
                latm_layout_ = AacLayout{profile, aac_rates[frequency], channels, asc.get(1) ? 960u : 1024u};
        }
    }
    if (latm_layout_) audio_frame(*latm_layout_, offset, latm_layout_->frame_samples);
    else if (format_.framing == Framing::latm_element)
        forget_audio_clock(); // This element precedes the first usable StreamMuxConfig.
    else if (format_.framing == Framing::loas && suffix_ == ".loas")
        audio_frame({}, offset, 0); // Native passthrough keeps frames preceding the first StreamMuxConfig.
}

bool ElementaryWriter::selects_dolby_substream(int id) const {
    if (id != 0x72 && id != 0x76)
        throw std::runtime_error("Missing or unknown Blu-ray TrueHD/AC-3 PES stream ID extension");
    return id == (suffix_ == ".ac3" ? 0x76 : 0x72);
}

void ElementaryWriter::write(Bytes unit, const PacketTime& time) {
    if (time.restart_audio_clock || (!time.use_audio_frame_duration && !time.pts)) forget_audio_clock();
    if (select_part_ && time.pts) {
        // Only the last anchor before the earliest pending header can still be used.
        const auto pending_start = input_end_ - pending_adts_.size() - pending_loas_.size();
        while (anchors_.size() > 1 && anchors_[1].first <= pending_start) anchors_.pop_front();
        anchors_.emplace_back(input_end_, *time.pts);
    }
    input_end_ += unit.size();
    if (adts_ || (select_part_ && format_.suffix == ".aac")) { write_adts(unit); return; }
    switch (format_.framing) {
    case Framing::bd_pgs:
        // A standalone clip has no title origin. SUP stores the low 32 bits of the source clock.
        write_bd_pgs(unit, time, static_cast<int64_t>(time.raw_pts90.value_or(0)), std::nullopt);
        break;
    case Framing::bd_truehd:
        if (selects_dolby_substream(time.pes_stream_id_extension)) put(unit);
        break;
    case Framing::bd_lpcm: write_bd_pcm(unit, time, {}, {}); break;
    case Framing::nal_lengths: write_nals(unit); break;
    case Framing::latm_element: {
        const size_t count = part_starts_.size();
        observe_latm(unit, input_end_ - unit.size());
        if (count != part_starts_.size()) part_starts_.back().deferred = time.deferred_audio_pts;
        if (out_) write_latm(unit);
        if (!time.use_audio_frame_duration) forget_audio_clock();
        break;
    }
    case Framing::loas:
        if (suffix_ == ".aac" || select_part_) convert_loas(unit);
        else put(unit);
        break;
    default: put(unit); break;
    }
}

void ElementaryWriter::write_bd_pcm(Bytes unit, const PacketTime& time, std::optional<uint32_t> in, std::optional<uint32_t> end) {
    bytes_ += pcm_.write(*out_, unit, time, in, end);
}

void ElementaryWriter::write_bd_pgs(Bytes unit, const PacketTime& time, int64_t clip_midpoint, std::optional<int64_t> title_origin) {
    if (suffix_ == ".pgs") { put(unit); return; }
    auto stamp = [&](size_t index, int64_t source_time) {
        const auto ticks = title_origin ? std::max<int64_t>(0, *title_origin + source_time) : uint32_t(source_time);
        if (ticks > UINT32_MAX) throw std::runtime_error("Subtitle time exceeds the 32-bit SUP timestamp range");
        for (unsigned i = 0; i < 4; ++i) sup_header_[index + i] = uint8_t(ticks >> (24 - i * 8));
    };
    while (!unit.empty()) {
        if (pgs_remaining_) {
            const auto count = std::min(pgs_remaining_, unit.size());
            put(unit.first(count));
            pgs_remaining_ -= count;
            unit = unit.subspan(count);
            continue;
        }
        if (!pgs_prefix_) {
            if (!time.raw_pts90) throw std::runtime_error("PGS segment lacks a presentation timestamp");
            sup_header_ = {'P', 'G'};
            const auto pts = unwrap90(*time.raw_pts90, clip_midpoint);
            stamp(2, pts);
            stamp(6, time.raw_dts90 ? unwrap90(*time.raw_dts90, pts) : pts);
        }
        const auto count = std::min(3 - pgs_prefix_, unit.size());
        std::copy_n(unit.begin(), count, sup_header_.begin() + 10 + pgs_prefix_);
        pgs_prefix_ += count;
        unit = unit.subspan(count);
        if (pgs_prefix_ == 3) {
            put(sup_header_);
            pgs_remaining_ = (size_t(sup_header_[11]) << 8) | sup_header_[12];
            pgs_prefix_ = 0;
        }
    }
}

void ElementaryWriter::adjust_adts(AdtsHeader header, size_t leading_bytes, int64_t frames) {
    adts_ = header;
    leading_bytes_ = leading_bytes;
    edit_frames_ = frames;
}

void ElementaryWriter::write_adts(Bytes data) {
    const size_t skip = std::min(leading_bytes_, data.size());
    leading_bytes_ -= skip;
    pending_adts_.insert(pending_adts_.end(), data.begin() + skip, data.end());
    Bytes input = pending_adts_;
    size_t skipped = 0;
    while (input.size() >= 7) {
        auto h = adts_header(input);
        if (!h) {
            if (adts_ && !recover_adts_) throw std::runtime_error("Lost ADTS frame sync");
            ++skipped;
            input = input.subspan(1);
            continue;
        }
        if (!adts_ && skipped) { put({input.data() - skipped, skipped}); skipped = 0; }
        if (input.size() < h->length) break;
        if (recover_adts_) {
            if (input.size() < h->length + 7) break;
            const auto next = adts_header(input.subspan(h->length));
            if (!next || h->rate != next->rate || h->profile != next->profile || h->channels != next->channels) {
                input = input.subspan(1);
                continue;
            }
        }
        if (adts_ && (first_adts_ || edit_frames_)) {
            if (h->rate != adts_->rate || h->samples != adts_->samples)
                throw std::runtime_error("AAC frame duration changed during delay compensation");
            if (first_adts_ && (h->channels != adts_->channels || h->profile != adts_->profile))
                throw std::runtime_error("Initial AAC configuration differs from delay analysis");
        }
        recover_adts_ = false;
        first_adts_ = false;
        auto frame = input.first(h->length);
        audio_frame({h->profile, h->rate, h->channels, 1024, (frame[1] & 8) != 0},
                    input_end_ - input.size(), h->samples, edit_frames_ >= 0);
        while (edit_frames_ > 0) { put(frame); --edit_frames_; }
        if (edit_frames_ < 0) ++edit_frames_;
        else put(frame);
        input = input.subspan(h->length);
    }
    if (!adts_ && skipped) put({input.data() - skipped, skipped});
    pending_adts_.erase(pending_adts_.begin(), pending_adts_.end() - input.size());
}

void ElementaryWriter::convert_loas(Bytes pes) {
    pending_loas_.insert(pending_loas_.end(), pes.begin(), pes.end());
    Bytes input = pending_loas_;
    const bool native = suffix_ == ".loas";
    size_t skipped = 0;
    while (input.size() >= 3) {
        if (input[0] != 0x56 || (input[1] & 0xe0) != 0xe0) {
            if (!native && loas_synced_) throw std::runtime_error("Lost LOAS synchronization converting to .aac. Supported passthrough: .loas");
            ++skipped;
            input = input.subspan(1);
            continue;
        }
        if (native && skipped) { put({input.data() - skipped, skipped}); skipped = 0; }
        const size_t size = (size_t(input[1] & 31) << 8) | input[2];
        if (input.size() < 3 + size) break;
        const auto sample = input.subspan(3, size);
        observe_latm(sample, input_end_ - input.size());
        if (native) put(input.first(3 + size));
        else write_latm(sample);
        loas_synced_ = true;
        input = input.subspan(3 + size);
    }
    if (native && skipped) put({input.data() - skipped, skipped});
    pending_loas_.erase(pending_loas_.begin(), pending_loas_.end() - input.size());
}

void ElementaryWriter::finish() {
    if (format_.framing == Framing::bd_lpcm) bytes_ += pcm_.finish(*out_);
    if (pgs_prefix_ || pgs_remaining_) throw std::runtime_error("Incomplete PGS segment at end of output");
    if (adts_ && (edit_frames_ || !bytes_)) throw std::runtime_error("Audio ends before delay compensation is complete");
    if (!pending_adts_.empty()) {
        if (adts_) warning_("Incomplete trailing ADTS frame discarded");
        else put(pending_adts_);
    }
    if (!pending_loas_.empty()) {
        if (suffix_ == ".loas") put(pending_loas_);
        else warning_("Incomplete trailing LOAS frame discarded");
    }
}

void ElementaryWriter::reset() {
    pcm_.reset();
    if (pgs_prefix_ || pgs_remaining_) throw std::runtime_error("Incomplete PGS segment at stream boundary");
    if (adts_) {
        if (edit_frames_ || first_adts_) throw std::runtime_error("Discontinuity during AAC start adjustment");
        pending_adts_.clear();
        recover_adts_ = true;
    }
    if (!adts_ && !pending_adts_.empty()) { put(pending_adts_); pending_adts_.clear(); }
    if (suffix_ == ".loas" && !pending_loas_.empty()) put(pending_loas_);
    forget_audio_clock();
    latm_layout_.reset();
    pending_loas_.clear();
    loas_synced_ = false;
    config_.reset();
}
}
