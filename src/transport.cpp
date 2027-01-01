#include "transport.hpp"
#include "mmts.hpp"
#include "check.hpp"

#include <algorithm>
#include <cstring>
#include <sstream>
#include <stdexcept>

namespace ts_tools {
namespace {
constexpr size_t max_pes = 4 * 1024 * 1024;
bool sync_run(Bytes bytes, size_t stride, size_t min_packets = 2) {
    const size_t count = std::min<size_t>(5, bytes.size() / stride);
    if (count < min_packets) return false;
    const size_t prefix = stride == 192 ? 4 : 0;
    for (size_t i = 0; i < count; ++i)
        if (bytes[prefix + i * stride] != 0x47) return false;
    return true;
}
uint16_t be16(Bytes b, size_t i) { return uint16_t((b[i] << 8) | b[i + 1]); }
uint32_t section_crc(Bytes b) {
    return (uint32_t(be16(b, b.size() - 4)) << 16) | be16(b, b.size() - 2);
}
bool is_video(uint8_t t) { return t == 1 || t == 2 || t == 0x1b || t == 0x24 || t == 0x42; }
bool is_audio(uint8_t t) { return t == 3 || t == 4 || t == 0x0f || t == 0x11 || t == 0x81; }
bool carries_sections(uint8_t type) {
    // Private sections, DSM-CC, MPEG-4 SL, metadata sections/carousels, and section-based access units.
    return type == 0x05 || (type >= 0x0a && type <= 0x0d) || type == 0x13 ||
           (type >= 0x16 && type <= 0x18) || type == 0x2c || type == 0x2f || type == 0x30;
}
bool has_pes_header(uint8_t id) {
    return id != 0xbc && id != 0xbe && id != 0xbf && id != 0xf0 && id != 0xf1 &&
           id != 0xff && id != 0xf2 && id != 0xf8;
}
// ISO/IEC 13818-1 PES_extension_flag_2. Offsets are bounded by PES_header_data_length.
int extended_stream_id(Bytes header) {
    const unsigned flags = header[7];
    if (!(flags & 1) || (flags >> 6) == 1) return -1;
    size_t pos = 9;
    if (flags & 0x80) pos += 5;
    if (flags & 0x40) pos += 5;
    if (flags & 0x20) pos += 6;
    if (flags & 0x10) pos += 3;
    if (flags & 8) ++pos;
    if (flags & 4) ++pos;
    if (flags & 2) pos += 2;
    if (pos >= header.size()) return -1;
    const auto extension = header[pos++];
    if (!(extension & 1)) return -1;
    if (extension & 0x80) pos += 16;
    if (extension & 0x40) {
        if (pos >= header.size()) return -1;
        pos += 1 + header[pos];
    }
    if (extension & 0x20) pos += 2;
    if (extension & 0x10) pos += 2;
    if (pos >= header.size()) return -1;
    const auto length = header[pos++];
    if (!(length & 0x80) || !(length & 0x7f) || (length & 0x7fu) > header.size() - pos) return -1;
    return header[pos] & 0x80 ? -1 : header[pos];
}
bool same_payload_packet(Bytes packet, Bytes previous, bool has_pcr) {
    // A retransmission may update its six PCR bytes while repeating the payload and flags.
    if (!has_pcr) return std::equal(packet.begin(), packet.end(), previous.begin());
    return std::equal(packet.begin(), packet.begin() + 6, previous.begin()) &&
           std::equal(packet.begin() + 12, packet.end(), previous.begin() + 12);
}
}

std::optional<size_t> find_ttml(Bytes payload, bool require_root) {
    const std::string_view data(reinterpret_cast<const char*>(payload.data()), payload.size());
    // Only inspect a short encapsulation prefix. A full document is validated separately.
    for (size_t pos = 0; pos < std::min<size_t>(data.size(), require_root ? 512 : 64); ++pos) {
        if (!require_root && data.substr(pos).starts_with("<?xml")) return pos;
        if (data[pos] != '<') continue;
        const size_t end = data.find_first_of(" \t\r\n>/", pos + 1);
        if (end == data.npos) continue;
        const auto name = data.substr(pos + 1, end - pos - 1);
        const size_t colon = name.find(':');
        if ((colon == name.npos ? name : name.substr(colon + 1)) == "tt") return pos;
    }
    return {};
}

bool is_b24(Bytes b) { return b.size() >= 3 && b[0] == 0x80 && b[1] == 0xff; }

uint32_t mpeg_crc(Bytes bytes) {
    uint32_t crc = 0xffffffff;
    for (uint8_t b : bytes) {
        crc ^= uint32_t(b) << 24;
        for (int i = 0; i < 8; ++i)
            crc = (crc << 1) ^ ((crc & 0x80000000) ? 0x04c11db7 : 0);
    }
    return crc;
}

std::optional<int64_t> decode_pts(Bytes b, unsigned prefix) {
    if (b.size() < 5 || (b[0] >> 4) != prefix || !(b[0] & 1) || !(b[2] & 1) || !(b[4] & 1))
        return {};
    return (int64_t(b[0] & 14) << 29) | (int64_t(b[1]) << 22) |
           (int64_t(b[2] & 254) << 14) | (int64_t(b[3]) << 7) | (b[4] >> 1);
}

int64_t unwrap90(uint64_t raw, int64_t reference) {
    constexpr int64_t period = int64_t{1} << 33;
    auto delta = (static_cast<int64_t>(raw) - reference) % period;
    if (delta > period / 2) delta -= period;
    if (delta < -period / 2) delta += period;
    return reference + delta;
}

Time unwrap_time(uint64_t raw, uint64_t modulus, uint64_t rate, std::optional<Time> reference) {
    int64_t ticks = static_cast<int64_t>(raw);
    const auto period = static_cast<int64_t>(modulus);
    if (reference) {
        // Split the multiplication so that long recordings do not overflow.
        const int64_t ref = (*reference / 1000000) * static_cast<int64_t>(rate) +
                            (*reference % 1000000) * static_cast<int64_t>(rate) / 1000000;
        ticks += (ref / period) * period;
        if (ticks - ref > period / 2) ticks -= period;
        else if (ref - ticks > period / 2) ticks += period;
    }
    return (ticks / static_cast<int64_t>(rate)) * 1000000 +
           (ticks % static_cast<int64_t>(rate)) * 1000000 / static_cast<int64_t>(rate);
}

Demuxer::Demuxer(TransportOptions options, Warning warning,
                 std::function<void(const CaptionPacket&)> on_caption, ElementaryConsumer* media)
    : options_(options), warning_(std::move(warning)), on_caption_(std::move(on_caption)), media_(media) {
    kinds_[0] = Kind::section;
    if (media_ && !options_.initial_ts_av.empty()) {
        streams_ = options_.initial_ts_av;
        media_->catalog(streams_);
        for (const auto& s : streams_)
            if (media_->selected(s.pid)) kinds_[s.pid] = Kind::elementary;
    }
    if (options_.check) warning_ = [this](const std::string& message) {
        options_.check->event(message.c_str(), check_offset_, check_pid_);
    };
    if (options_.pid && *options_.pid < kinds_.size()) kinds_[*options_.pid] = Kind::caption;
}

bool Demuxer::read(const InputFiles& files, const ReadLimits& limits) {
    InputReader input(files);
    joined_ = files.joined();
    constexpr size_t block_size = 1024 * 1024;
    std::vector<uint8_t> buffer(block_size + 2048);
    size_t remaining = 0;
    uint64_t base = files.origin();
    bool eof = false, lost_sync = false;
    bool reported_sync_loss = false;
    while (!eof) {
        if (bytes_read_ >= limits.bytes || (bytes_read_ && limits.stop && limits.stop())) return false;
        const auto request = static_cast<size_t>(std::min<uint64_t>(block_size, limits.bytes - bytes_read_));
        const size_t count = input.read({buffer.data() + remaining, request});
        eof = input.eof();
        bytes_read_ += count;
        if (limits.on_progress) limits.on_progress(bytes_read_);
        const size_t size = remaining + count;
        size_t pos = 0;
        if (!packet_size_) {
            const Bytes initial(buffer.data(), size);
            if (options_.packet_size == -1 || (options_.packet_size == 0 && probe_mmts(initial))) {
                if (joined_) throw std::runtime_error("Joined transport input supports TS and M2TS only");
                packet_size_ = -1;
                auto result = read_mmts(input, initial, options_, warning_, on_caption_, media_, limits);
                streams_ = std::move(result.streams); service_ = result.service;
                services_ = std::move(result.services);
                origin_ = result.origin; end_time_ = result.end;
                bytes_read_ = result.bytes; packets_read_ = result.packets;
                return input.eof();
            }
            if (options_.pid && *options_.pid > 8190) throw std::runtime_error("TS PID must be at most 8190");
            for (; pos + 2 * 188 <= size; ++pos) {
                for (const int stride : {188, 192}) {
                    if (options_.packet_size && stride != options_.packet_size) continue;
                    if (sync_run(initial.subspan(pos), stride)) { packet_size_ = stride; break; }
                }
                if (packet_size_) break;
            }
            if (!packet_size_) {
                if (!options_.disc_clip || !options_.check)
                    throw std::runtime_error("No TS/M2TS/MMTS synchronization found in first input block");
                // CLPI supplies the packet stride even if the first block is unreadable as TS.
                packet_size_ = 192;
                pos = 0;
            }
            if (pos && options_.check) {
                const bool loss = options_.disc_clip || pos >= static_cast<size_t>(packet_size_);
                if (base + pos > options_.check->report_from())
                    options_.check->event(loss ? "TS_SYNC_LOSS" : "TS_LEADING_BYTES", std::max(base, options_.check->report_from()), -1, loss);
            }
            else if (pos) warning_("Skipped leading bytes before TS synchronization");
        }
        const size_t stride = static_cast<size_t>(packet_size_);
        const size_t prefix = stride == 192 ? 4 : 0;
        while (pos + stride <= size) {
            if (buffer[pos + prefix] != 0x47 || lost_sync) {
                const Bytes ahead(buffer.data() + pos, size - pos);
                if (joined_ && sync_run(ahead, stride == 188 ? 192 : 188, 5))
                    throw std::runtime_error("TS packet size changed in joined input" + files.location(base + pos));
                if (!lost_sync) {
                    allow_preroll_ = false;
                    if (options_.check) {
                        reported_sync_loss = base + pos >= options_.check->report_from();
                        if (reported_sync_loss) options_.check->event("TS_SYNC_LOSS", base + pos);
                        options_.check->reset();
                    } else warning_("TS synchronization lost at byte " + std::to_string(base + pos));
                    for (auto& [pid, a] : assembly_) { reset_media(pid); a.clear(); a.cc = -1; }
                    lost_sync = true;
                }
                if (pos + 5 * stride > size && !eof) break;
                if (!sync_run(ahead, stride)) {
                    if (options_.check && !reported_sync_loss && base + pos >= options_.check->report_from()) {
                        options_.check->event("TS_SYNC_LOSS", base + pos);
                        reported_sync_loss = true;
                    }
                    ++pos;
                    continue;
                }
                lost_sync = false;
            }
            std::optional<uint32_t> arrival;
            if (prefix) arrival = ((uint32_t(buffer[pos]) << 24) | (uint32_t(buffer[pos + 1]) << 16) |
                                   (uint32_t(buffer[pos + 2]) << 8) | buffer[pos + 3]) & 0x3fffffff;
            const Bytes bytes(buffer.data() + pos + prefix, 188);
            if (options_.check) options_.check->packet(*this, bytes, base + pos);
            else packet(bytes, base + pos, arrival);
            ++packets_read_;
            pos += stride;
        }
        remaining = size - pos;
        if (remaining) std::memmove(buffer.data(), buffer.data() + pos, remaining);
        base += pos;
    }
    if (remaining && options_.check) options_.check->event("TS_TRAILING_BYTES", base, -1, options_.disc_clip);
    else if (remaining) warning_("Incomplete trailing TS packet ignored");
    for (auto& [pid, a] : assembly_) {
        if (!a.collecting || a.data.empty()) continue;
        if (options_.disc_clip && pmt_version_ >= 0 && kinds_[pid] == Kind::section) continue;
        if (options_.check) {
            options_.check->event("TS_TRAILING_UNIT", base, pid, false);
        } else if (kinds_[pid] != Kind::av && a.expected && *a.expected == 0) emit_pes(pid, a);
        else warning_("Incomplete trailing unit on PID " + std::to_string(pid) + " ignored");
    }
    return true;
}

Bytes Demuxer::pending_pes_payload(uint16_t pid) const {
    const auto it = assembly_.find(pid);
    if (it == assembly_.end() || kinds_[pid] != Kind::elementary || !it->second.collecting) return {};
    const Bytes b = it->second.data;
    if (b.size() < 9 || !has_pes_header(b[3]) || (b[6] & 0xc0) != 0x80) return {};
    const size_t header = 9 + b[8];
    return header < b.size() ? b.subspan(header) : Bytes{};
}

void Demuxer::discontinuity() {
    ++segment_;
    pcr_.reset(); origin_.reset(); end_time_.reset(); last_pts_.reset();
    av_.reset(); pcr_origin_.reset();
    for (auto& [pid, a] : assembly_) { reset_media(pid); a.clear(); a.cc = -1; }
    warning_("Program clock discontinuity: starting segment " + std::to_string(segment_));
}

void Demuxer::reset_media(uint16_t pid) {
    if (media_ && media_->reset && kinds_[pid] == Kind::elementary) media_->reset(pid);
}

void Demuxer::packet(Bytes b, uint64_t offset, std::optional<uint32_t> arrival) {
    packet_offset_ = offset;
    if (arrival) {
        ats_ = unwrap_time(*arrival, uint64_t{1} << 30, 27000000, ats_);
        if (!ats_origin_) ats_origin_ = ats_;
    }
    const uint16_t pid = be16(b, 1) & 0x1fff;
    const Kind kind = kinds_[pid];
    if (kind == Kind::elementary && media_ && !media_->selected(pid)) return;
    if (kind == Kind::skip && (!pcr_pid_ || pid != *pcr_pid_)) return;
    auto& a = assembly_[pid];
    if (b[1] & 0x80) {
        reset_media(pid);
        warning_("Damaged TS packet on PID " + std::to_string(pid)); a.clear(); a.cc = -1; return;
    }
    const unsigned afc = (b[3] >> 4) & 3;
    if (!afc) { warning_("Invalid TS adaptation control"); reset_media(pid); a.clear(); a.cc = -1; return; }
    const size_t payload = (afc & 2) ? 5 + b[4] : 4;
    if (payload > b.size()) { warning_("Invalid adaptation field length"); reset_media(pid); a.clear(); a.cc = -1; return; }
    const bool has_payload = (afc & 1) && payload < b.size();
    const bool has_pcr = (afc & 2) && b[4] >= 7 && (b[5] & 0x10);
    const int cc = b[3] & 15;
    const bool duplicate = has_payload && cc == a.cc && same_payload_packet(b, a.last_packet, has_pcr);
    if (afc & 2) {
        if (!duplicate && b[4] && (b[5] & 0x80)) {
            if (pcr_pid_ && pid == *pcr_pid_) discontinuity();
            else { reset_media(pid); a.clear(); a.cc = -1; }
        }
        if (pcr_pid_ && pid == *pcr_pid_ && has_pcr) {
            const uint64_t base = (uint64_t(b[6]) << 25) | (uint64_t(b[7]) << 17) |
                                  (uint64_t(b[8]) << 9) | (uint64_t(b[9]) << 1) | (b[10] >> 7);
            const unsigned ext = ((b[10] & 1) << 8) | b[11];
            if (ext >= 300) warning_("Invalid PCR extension");
            else {
                auto next = unwrap_time(base * 300 + ext, (uint64_t{1} << 33) * 300, 27000000,
                                        pcr_ ? pcr_ : last_pts_);
                if (pcr_ && next < *pcr_ - 1000000) { discontinuity(); next = unwrap_time(base * 300 + ext, (uint64_t{1} << 33) * 300, 27000000, {}); }
                pcr_ = next;
                if (!pcr_origin_) pcr_origin_ = next;
                end_time_ = std::max(end_time_.value_or(next), next);
            }
        }
    }
    if (!has_payload) {
        a.last_packet[0] = 0; // Break adjacency for duplicate detection without advancing the payload CC.
        return;
    }
    if (duplicate) return;
    if (a.cc >= 0 && cc != ((a.cc + 1) & 15)) {
        warning_("Continuity gap on PID " + std::to_string(pid) + " at byte " + std::to_string(offset));
        reset_media(pid);
        a.clear();
    }
    a.cc = cc;
    std::copy(b.begin(), b.end(), a.last_packet.begin());
    if (kind == Kind::skip) return; // A dedicated PCR PID can carry an unused payload.
    if (b[3] & 0xc0) {
        warning_("Scrambled TS payload skipped on PID " + std::to_string(pid)); reset_media(pid); a.clear(); return;
    }
    const bool start = b[1] & 0x40;
    if (kind == Kind::section) section_bytes(pid, a, b.subspan(payload), start);
    else pes_bytes(pid, a, b.subspan(payload), start,
                   {offset, segment_, {}, pcr_, ats_, origin_, av_, pcr_origin_, ats_origin_});
}

void Demuxer::section_bytes(uint16_t pid, Assembly& a, Bytes b, bool start) {
    auto append = [&](Bytes data, bool allow_new) {
        size_t pos = 0;
        while (pos < data.size()) {
            if (a.data.empty()) {
                if (!allow_new || data[pos] == 0xff) return;
                a.collecting = true;
            }
            const size_t target = a.expected.value_or(3);
            const size_t n = std::min(target - a.data.size(), data.size() - pos);
            a.data.insert(a.data.end(), data.begin() + pos, data.begin() + pos + n);
            pos += n;
            if (!a.expected && a.data.size() == 3) {
                const size_t length = 3 + (be16(a.data, 1) & 0x0fff);
                if (length < 8 || length > 1024) { warning_("Invalid PSI section length"); a.clear(); return; }
                a.expected = length;
            }
            if (a.expected && a.data.size() == *a.expected) {
                section(pid, a.data);
                a.clear();
                if (!allow_new) return;
            }
        }
    };
    if (start) {
        if (b.empty() || size_t(b[0]) + 1 > b.size()) { warning_("Invalid PSI pointer field"); a.clear(); return; }
        const size_t pointer = b[0];
        if (a.collecting) append(b.subspan(1, pointer), false);
        if (!a.data.empty()) warning_("Incomplete PSI section before new section");
        a.clear();
        append(b.subspan(1 + pointer), true);
    } else if (a.collecting) append(b, false);
}

void Demuxer::check_routes() {
    decltype(kinds_) next{};
    next[0] = Kind::section;
    for (const auto& [pid, program] : checked_pmts_) {
        next[pid] = Kind::section;
        for (const auto& s : program.streams) {
            const bool bd_pes = s.hdmv && ((s.type >= 0x80 && s.type <= 0x86) ||
                s.type == 0x91 || s.type == 0x92 || s.type == 0xa1 || s.type == 0xa2 || s.type == 0xea);
            if (is_video(s.type) || is_audio(s.type) || s.type == 6 || s.type == 0x90 || bd_pes)
                next[s.pid] = Kind::av;
        }
    }
    for (auto& [pid, a] : assembly_) if (next[pid] != kinds_[pid]) a.clear();
    kinds_ = next;
}

bool Demuxer::has_pmt() const {
    if (!options_.check) return pmt_version_ >= 0;
    return std::any_of(checked_pmts_.begin(), checked_pmts_.end(),
                       [](const auto& p){ return p.second.version >= 0; });
}

void Demuxer::collect_pat(Bytes b) {
    if (b.size() < 12 || (b.size() - 12) % 4 || b[6] > b[7]) { warning_("Invalid PAT length"); return; }
    const int version = (be16(b, 3) << 5) | ((b[5] >> 1) & 31);
    if (version != pat_version_) { pat_parts_.clear(); pat_version_ = version; }
    const auto crc = section_crc(b);
    auto [it, added] = pat_parts_.try_emplace(b[6], PatPart{crc, {}});
    if (!added) {
        if (joined_ && it->second.crc != crc) throw std::runtime_error("PAT changed without a version update in joined input");
        return;
    }
    for (size_t i = 8; i + 4 <= b.size() - 4; i += 4) {
        const auto service = be16(b, i);
        if (!service) continue;
        it->second.entries.emplace_back(service, be16(b, i + 2) & 0x1fff);
        if (joined_ && options_.check && !service_ && (!options_.service || *options_.service == service))
            service_ = service;
    }
    if (pat_parts_.size() != size_t(b[7]) + 1) return;
    decltype(checked_pmts_) next;
    bool found_service = false;
    for (const auto& [number, part] : pat_parts_) {
        (void)number;
        for (auto [service, pid] : part.entries) {
            if (service == service_) found_service = true;
            if (!options_.check) continue;
            auto old = checked_pmts_.find(pid);
            next.emplace(pid, old != checked_pmts_.end() && old->second.service == service ?
                         std::move(old->second) : CheckedProgram{service});
        }
    }
    if (joined_ && service_ && !found_service) throw std::runtime_error("Selected service disappeared from joined input");
    if (!options_.check) return;
    checked_pmts_ = std::move(next);
    check_routes();
}

void Demuxer::section(uint16_t pid, Bytes b) {
    if (b.size() < 8) return;
    if (!options_.check && (!(b[1] & 0x80) || !(b[5] & 1))) return;
    if (mpeg_crc(b) != 0) {
        if (options_.check) options_.check->event("PSI_CRC_ERROR", check_offset_, pid);
        else warning_("PSI CRC mismatch on PID " + std::to_string(pid));
        return;
    }
    if (!(b[1] & 0x80) || b[0] != (pid == 0 ? 0 : 2)) { warning_("Invalid program table header"); return; }
    if (!(b[5] & 1)) return;
    if (pid == 0 && b[0] == 0) {
        if (initial_tsid_ && *initial_tsid_ != be16(b, 3)) {
            if (joined_) throw std::runtime_error("Transport stream ID changed in joined input");
            allow_preroll_ = false;
        }
        initial_tsid_ = be16(b, 3);
        if (options_.check || joined_) collect_pat(b);
        if (options_.check) return;
        for (size_t i = 8; i + 4 <= b.size() - 4; i += 4)
            if (const auto id = be16(b, i)) services_.insert(id);
        bool matched = false;
        for (size_t i = 8; i + 4 <= b.size() - 4; i += 4) {
            const uint16_t service = be16(b, i), pmt = be16(b, i + 2) & 0x1fff;
            if (!service || (options_.service && service != *options_.service) || (service_ && service != *service_)) continue;
            service_ = service;
            matched = true;
            if (pmt_pid_ != pmt) {
                if (pmt_pid_) allow_preroll_ = false;
                if (pmt_pid_) { kinds_[*pmt_pid_] = Kind::skip; assembly_[*pmt_pid_].clear(); }
                assembly_[pmt].clear(); assembly_[pmt].cc = -1;
                pmt_pid_ = pmt; pmt_version_ = -1; kinds_[pmt] = Kind::section;
            }
            break;
        }
        if (!matched && !b[6] && !b[7]) allow_preroll_ = false;
    } else if (b[0] == 2 && (options_.check ? checked_pmts_.contains(pid) :
                             (pmt_pid_ && pid == *pmt_pid_ && be16(b, 3) == service_))) {
        if (b.size() < 16) { warning_("Invalid PMT length"); return; }
        if (options_.check && be16(b, 3) != checked_pmts_.at(pid).service) return;
        const int version = (b[5] >> 1) & 31;
        const uint32_t crc = section_crc(b);
        if ((options_.check ? checked_pmts_.at(pid).version : pmt_version_) == version) {
            if (joined_ && (options_.check ? checked_pmts_.at(pid).crc : pmt_crc_) != crc)
                throw std::runtime_error("PMT changed without a version update in joined input");
            return;
        }
        if (b[6] || b[7]) { warning_("Multi-section PMT is not supported"); return; }
        size_t pos = 12 + (be16(b, 10) & 0x0fff);
        std::vector<StreamInfo> streams;
        if (pos > b.size() - 4) { warning_("Invalid PMT program descriptors"); return; }
        bool hdmv = options_.disc_clip;
        for (size_t d = 12; d < pos;) {
            if (pos - d < 2 || size_t(b[d + 1]) + 2 > pos - d) { warning_("Truncated PMT program descriptor"); return; }
            if (b[d] == 5 && b[d + 1] >= 4 && std::memcmp(b.data() + d + 2, "HDMV", 4) == 0) hdmv = true;
            d += 2 + b[d + 1];
        }
        while (pos + 5 <= b.size() - 4) {
            StreamInfo info{uint16_t(be16(b, pos + 1) & 0x1fff), b[pos]};
            info.hdmv = hdmv && info.type >= 0x80;
            const size_t end = pos + 5 + (be16(b, pos + 3) & 0x0fff);
            if (end > b.size() - 4) { warning_("Invalid PMT ES descriptors"); return; }
            for (size_t d = pos + 5; d < end;) {
                if (end - d < 2) { warning_("Truncated PMT descriptor"); return; }
                const size_t next = d + 2 + b[d + 1];
                if (next > end) { warning_("Truncated PMT descriptor"); return; }
                if (b[d] == 0x52 && b[d + 1] >= 1) info.component_tag = b[d + 2];
                if (b[d] == 0x0a && b[d + 1] >= 4 &&
                    std::all_of(b.begin() + d + 2, b.begin() + d + 5,
                                [](uint8_t c) { return c >= 'a' && c <= 'z'; }))
                    info.language.assign(reinterpret_cast<const char*>(b.data() + d + 2), 3);
                if (b[d] == 0xfd && b[d + 1] >= 2) info.data_component = be16(b, d + 2);
                d = next;
            }
            streams.push_back(info); pos = end;
        }
        if (pos != b.size() - 4) { warning_("Invalid PMT trailing bytes"); return; }
        if (options_.check) {
            auto& program = checked_pmts_.at(pid);
            program.streams = std::move(streams);
            program.version = version;
            program.crc = crc;
            check_routes();
            return;
        }
        const uint16_t next_pcr = be16(b, 8) & 0x1fff;
        // On the second pass, complete A/V PES may precede the recording's first PMT.
        // Seed only from the first nearby validated table, never from a later PID remap.
        if (allow_preroll_) {
            if (packet_offset_ <= 2 * 1024 * 1024)
                for (const auto& s : streams)
                    if (is_audio(s.type) || is_video(s.type) || (s.hdmv && ((s.type >= 0x80 && s.type <= 0x86) || s.type == 0x90 || s.type == 0xea)))
                        initial_ts_av_.push_back(s);
            allow_preroll_ = false;
        }
        auto next_kinds = kinds_;
        for (const auto& old : streams_) next_kinds[old.pid] = Kind::skip;
        if (media_) {
            for (const auto& old : streams_) {
                if (std::any_of(streams.begin(), streams.end(), [&](const auto& s) { return old.same_component(s); })) continue;
                reset_media(old.pid);
                auto a = assembly_.find(old.pid);
                if (a != assembly_.end()) { a->second.clear(); a->second.cc = -1; }
            }
        }
        if (media_) media_->catalog(streams);
        for (const auto& info : streams) {
            if (media_) {
                if (media_->selected(info.pid) && !carries_sections(info.type))
                    next_kinds[info.pid] = Kind::elementary;
            } else if (is_video(info.type) || is_audio(info.type)) next_kinds[info.pid] = Kind::av;
            else if (info.type == 6 || (info.data_component >= 0 && !carries_sections(info.type)))
                next_kinds[info.pid] = Kind::caption;
        }
        if (options_.pid) {
            for (const auto& info : streams)
                if (next_kinds[info.pid] == Kind::caption && info.pid != *options_.pid) next_kinds[info.pid] = Kind::skip;
            next_kinds[*options_.pid] = Kind::caption;
        }
        // A version update alone must not discard a subtitle PES in progress.
        for (auto& [active_pid, a] : assembly_)
            if (next_kinds[active_pid] != kinds_[active_pid]) { a.clear(); a.cc = -1; }
        kinds_ = next_kinds;
        streams_ = std::move(streams);
        if (pcr_pid_ && *pcr_pid_ != next_pcr) discontinuity();
        pcr_pid_ = next_pcr;
        pmt_version_ = version;
        pmt_crc_ = crc;
    }
}

void Demuxer::pes_bytes(uint16_t pid, Assembly& a, Bytes b, bool start, PacketTime time) {
    if (start) {
        if (a.collecting && !a.data.empty()) {
            if (options_.check) options_.check->event("PES_INCOMPLETE", a.time.offset, pid);
            else if (a.expected && *a.expected == 0 && kinds_[pid] != Kind::av) emit_pes(pid, a);
            else { warning_("Incomplete PES before next start on PID " + std::to_string(pid)); reset_media(pid); }
        }
        a.clear(); a.collecting = true; a.time = time;
    }
    if (!a.collecting) return;
    if (options_.check) a.received += b.size();
    // AV streams need at most the PES header, never the elementary payload.
    const bool av = kinds_[pid] == Kind::av;
    size_t take = b.size();
    if (av) take = std::min(take, size_t(264) - a.data.size());
    if (a.expected && *a.expected) take = std::min(take, *a.expected - a.data.size());
    const size_t limit = kinds_[pid] == Kind::elementary ? 32 * 1024 * 1024 : max_pes;
    if (a.data.size() + take > limit) { warning_("PES exceeds assembly limit"); a.clear(); return; }
    a.data.insert(a.data.end(), b.begin(), b.begin() + take);
    if (a.data.size() < 6) return;
    if (a.data[0] || a.data[1] || a.data[2] != 1) {
        std::ostringstream message;
        message << "Invalid PES start code on PID 0x" << std::hex << pid << std::dec << " at byte " << a.time.offset;
        if (options_.check) options_.check->event("PES_START_CODE", a.time.offset, pid);
        else warning_(message.str());
        a.clear(); return;
    }
    if (!a.expected) {
        const auto length = be16(a.data, 4);
        a.expected = length ? size_t(length) + 6 : 0;
        if (*a.expected && a.data.size() > *a.expected) a.data.resize(*a.expected);
    }
    if (options_.check) {
        // Keep the header only, but count the complete body of bounded PES packets.
        if (!*a.expected || a.received >= *a.expected) {
            if (*a.expected || !has_pes_header(a.data[3]) ||
                (a.data.size() >= 9 && a.data.size() >= size_t(9 + a.data[8]))) {
                emit_pes(pid, a);
                a.clear();
            }
        }
    } else if (av) {
        if (a.data.size() >= 9 && a.data.size() >= size_t(9 + a.data[8])) { emit_pes(pid, a); a.clear(); }
    } else if (*a.expected && a.data.size() == *a.expected) { emit_pes(pid, a); a.clear(); }
}

void Demuxer::emit_pes(uint16_t pid, Assembly& a) {
    Bytes b = a.data;
    if (b.size() < 6) return;
    size_t header = 6;
    if (has_pes_header(b[3])) {
        if (b.size() < 9 || (b[6] & 0xc0) != 0x80) { warning_("Invalid MPEG-2 PES header"); return; }
        header = 9 + b[8];
        if (header > b.size()) { warning_("Truncated PES header"); return; }
        const unsigned flags = b[7] >> 6;
        if (flags == 1) warning_("Invalid PES timestamp flags");
        if (flags & 2) {
            const auto raw = b[8] >= (flags == 3 ? 10 : 5) ? decode_pts(b.subspan(9, 5), flags) : std::nullopt;
            if (!raw) warning_("Invalid PTS encoding on PID " + std::to_string(pid));
            else {
                a.time.raw_pts90 = *raw;
                const auto pcr = a.time.pcr ? a.time.pcr : pcr_;
                a.time.pts = unwrap_time(*raw, uint64_t{1} << 33, 90000, pcr ? pcr : last_pts_);
                last_pts_ = a.time.pts;
            }
            if ((options_.disc_clip || (kinds_[pid] == Kind::elementary && b[3] == 0xbd)) && flags == 3 && b[8] >= 10) {
                const auto dts = decode_pts(b.subspan(14, 5), 1);
                if (dts) a.time.raw_dts90 = *dts;
                else warning_("Invalid DTS encoding on PID " + std::to_string(pid));
            }
        }
    }
    if (kinds_[pid] == Kind::elementary) {
        if (header < b.size() && media_->selected(pid)) {
            if (b[3] == 0xfd) a.time.pes_stream_id_extension = extended_stream_id(b.first(header));
            if (media_->timed_unit) media_->timed_unit(pid, b.subspan(header), a.time);
            else media_->unit(pid, b.subspan(header));
        }
    } else if (kinds_[pid] == Kind::av) {
        if (a.time.pts) {
            if (!origin_) origin_ = a.time.pts;
            av_ = std::max(av_.value_or(*a.time.pts), *a.time.pts);
            end_time_ = std::max(end_time_.value_or(*a.time.pts), *a.time.pts);
        }
    } else if (kinds_[pid] == Kind::caption && header < b.size()) {
        if (!a.time.origin) a.time.origin = origin_;
        const auto stream = std::find_if(streams_.begin(), streams_.end(), [pid](const auto& s) { return s.pid == pid; });
        on_caption_({pid, b.subspan(header), a.time, stream == streams_.end() ? -1 : stream->data_component});
    }
}

} // namespace ts_tools
