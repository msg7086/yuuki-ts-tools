#include "mmts.hpp"
#include "check.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace ts_tools {
Time ntp_near(Time time, Time observation, Time period) {
    Time delta = (time % period - observation % period) % period;
    if (delta > period / 2) delta -= period;
    if (delta < -period / 2) delta += period;
    return observation + delta;
}
namespace {
constexpr size_t max_unit = 4 * 1024 * 1024;
uint16_t be16(Bytes b, size_t i) { return uint16_t((b[i] << 8) | b[i + 1]); }
uint32_t be32(Bytes b, size_t i) { return (uint32_t(be16(b, i)) << 16) | be16(b, i + 2); }
struct Invalid : std::runtime_error { using std::runtime_error::runtime_error; };
struct Unsupported : Invalid { using Invalid::Invalid; };

// A bounded cursor keeps the variable-length MMT tables readable.
struct Reader {
    Bytes bytes;
    Bytes take(size_t size) {
        if (size > bytes.size()) throw Invalid("Truncated MMTS field");
        auto result = bytes.first(size); bytes = bytes.subspan(size); return result;
    }
    unsigned u8() { return take(1)[0]; }
    uint16_t u16() { return be16(take(2), 0); }
    uint32_t u32() { return be32(take(4), 0); }
    Bytes sized8() { const auto n = u8(); return take(n); }
    Bytes sized16() { const auto n = u16(); return take(n); }
};

bool tlv_header(Bytes b) {
    return b.size() >= 4 && b[0] == 0x7f &&
           (b[1] == 1 || b[1] == 2 || b[1] == 3 || b[1] == 0xfe || b[1] == 0xff);
}
bool sync_at(Bytes b) {
    for (int n = 0; n < 3; ++n) {
        if (n >= 2 && b.empty()) return true;
        if (!tlv_header(b)) return false;
        const size_t size = 4 + be16(b, 2);
        if (size > b.size()) return false;
        if (b[1] == 3 && (size < 7 || (b[6] != 0x60 && b[6] != 0x61 && b[6] != 0x20 && b[6] != 0x21))) return false;
        b = b.subspan(size);
    }
    return true;
}
Time ntp_time(Bytes b) {
    return Time(be32(b, 0)) * 1000000 + ((uint64_t(be32(b, 4)) * 1000000) >> 32);
}

struct Fragments {
    std::vector<uint8_t> data;
    uint32_t sequence = 0, mpu = 0, movie = 0, sample = 0, first_offset = 0;
    std::optional<bool> fixed_offsets;
    bool seen_start = false;
    PacketTime time;
    std::optional<uint32_t> audio_mpu;
    unsigned audio_units = 0;
    bool audio_from_start = false;
    std::vector<std::pair<unsigned, std::shared_ptr<std::optional<Time>>>> undated_units;
    void clear() { data.clear(); }
    bool accepts_offset(uint32_t offset) {
        // Some recorders repeat the first offset. Follow one convention for the whole MFU.
        if (!fixed_offsets.has_value()) fixed_offsets = (offset == first_offset);
        if (*fixed_offsets) return offset == first_offset;
        return offset == uint64_t{first_offset} + data.size();
    }
    bool append(Bytes bytes, unsigned part, uint32_t seq) {
        if (part < 2) data.clear();
        else if (data.empty() || seq != sequence + 1) {
            data.clear(); return false;
        }
        if (bytes.size() > max_unit - data.size()) { data.clear(); throw Invalid("MMTS unit exceeds 4 MiB"); }
        data.insert(data.end(), bytes.begin(), bytes.end());
        sequence = seq;
        return part == 0 || part == 3;
    }
};
struct TimingInfo {
    int mode = -1, compression = 0;
    std::optional<Time> reference;
    std::optional<uint32_t> start_mpu;
};
struct AuSchedule {
    bool explicit_intervals = false;
    std::vector<std::optional<Time>> offsets;
};
struct Asset {
    StreamInfo info{};
    uint32_t id_scheme = 0;
    std::vector<uint8_t> id;
    bool same_asset(const Asset& other) const {
        return info.same_component(other.info) && id_scheme == other.id_scheme && id == other.id;
    }
    TimingInfo timing;
    std::optional<TimingInfo> previous_timing;
    std::map<uint32_t, Time> timestamps;
    std::map<uint32_t, AuSchedule> au_schedule;
};

// ARIB STD-B60, table 7-82. Video AUs are listed in decode order.
std::map<uint32_t, AuSchedule> au_schedule(Reader d, bool video) {
    std::map<uint32_t, AuSchedule> result;
    const auto flags = d.u8(), type = (flags >> 1) & 3;
    const auto scale = flags & 1 ? d.u32() : 0;
    const auto fixed = type == 1 ? d.u16() : 0;
    if (type == 3) return result;
    while (!d.bytes.empty()) {
        const auto mpu = d.u32();
        d.u8(); // leap indicator
        const auto decode_offset = d.u16();
        const auto count = d.u8();
        auto& schedule = result[mpu];
        schedule.explicit_intervals = type != 0;
        Time ticks = 0;
        std::optional<unsigned> first_interval;
        bool constant = true;
        for (unsigned i = 0; i < count; ++i) {
            const auto composition_offset = d.u16();
            const bool known = scale && schedule.explicit_intervals;
            std::optional<Time> offset;
            if (video) {
                if (scale && (i == 0 || known))
                    offset = (ticks + composition_offset - decode_offset) * 1000000 / scale;
            } else if (i == 0) offset = 0;
            else if (known) offset = ticks * 1000000 / scale;
            schedule.offsets.push_back(offset);
            const unsigned interval = type == 2 ? d.u16() : fixed;
            if (!first_interval) first_interval = interval;
            else if (interval != *first_interval) constant = false;
            ticks += interval;
        }
        // A variable presentation interval need not be the decode interval for a reordered AU.
        if (video && type == 2 && !constant && count > 1)
            std::fill(schedule.offsets.begin()+1, schedule.offsets.end(), std::nullopt);
    }
    return result;
}
struct Flow {
    std::optional<Time> first, clock;
    uint64_t first_offset = 0, last_offset = 0;
    std::map<uint16_t, Fragments> messages, captions;
    std::map<uint16_t, uint32_t> last_sequence;
};

class Parser {
public:
    Parser(const TransportOptions& options, Warning warning, std::function<void(const CaptionPacket&)> callback,
           ElementaryConsumer* media)
        : options_(options), warning_(std::move(warning)), callback_(std::move(callback)), media_(media) {}
    MmtsResult read(InputReader& input, Bytes initial, const ReadLimits& limits);
private:
    TransportOptions options_;
    Warning warning_;
    std::function<void(const CaptionPacket&)> callback_;
    ElementaryConsumer* media_;
    MmtsResult result_;
    std::map<uint32_t, Flow> flows_;
    std::map<std::string, uint32_t> addresses_;
    std::map<uint16_t, uint32_t> contexts_;
    uint32_t next_flow_ = 65536;
    std::optional<uint32_t> selected_flow_;
    std::optional<Time> ntp_epoch_; // Long NTP minus the selected flow's unwrapped packet clock.
    std::map<uint16_t, Asset> assets_;
    void tlv(unsigned type, Bytes b, uint64_t offset);
    uint32_t bind_context(uint16_t cid, const std::string& address);
    void mmtp(uint32_t flow_id, Bytes b, uint64_t offset);
    void signaling(uint32_t flow_id, uint16_t pid, Bytes b, uint32_t sequence);
    void message(uint32_t flow_id, Bytes b);
    void mpt(uint32_t flow_id, Bytes b);
    void mpu(Flow& flow, uint16_t pid, Bytes b, uint32_t sequence, PacketTime time);
    void audio_unit(uint16_t pid, Fragments& unit, Bytes data);
    void caption(uint16_t pid, uint32_t sequence, Bytes b, PacketTime time);
    void discard_fragments();
};

void Parser::discard_fragments() {
    for (auto& [id, flow] : flows_) {
        if (media_ && media_->reset && selected_flow_ == id)
            for (const auto& [pid, state] : flow.captions) { (void)state; media_->reset(pid); }
        flow.messages.clear(); flow.captions.clear(); flow.last_sequence.clear();
    }
}

MmtsResult Parser::read(InputReader& input, Bytes initial, const ReadLimits& limits) {
    constexpr size_t block = 1024 * 1024;
    std::vector<uint8_t> buffer(std::max(block, initial.size()) + 65540);
    std::copy(initial.begin(), initial.end(), buffer.begin());
    size_t size = initial.size();
    result_.bytes = size;
    uint64_t base = 0;
    bool eof = input.eof(), lost = false;
    for (;;) {
        size_t pos = 0;
        while (pos + 4 <= size) {
            Bytes b(buffer.data() + pos, size - pos);
            if (!tlv_header(b) || lost) {
                if (!lost) {
                    if (options_.check) options_.check->event("TLV_SYNC_LOSS", base + pos);
                    else warning_("TLV synchronization lost at byte " + std::to_string(base + pos));
                    discard_fragments(); lost = true;
                }
                if (!eof && b.size() < 3 * 65539) break;
                if (!sync_at(b)) { ++pos; continue; }
                lost = false;
            }
            const size_t length = be16(b, 2);
            if (length + 4 > b.size()) break;
            try { tlv(b[1], b.subspan(4, length), base + pos); }
            catch (const Unsupported& e) {
                if (options_.check) options_.check->event(e.what(), base + pos, -1, false);
                else warning_(std::string(e.what()) + " at byte " + std::to_string(base + pos));
            } catch (const Invalid& e) {
                if (options_.check) options_.check->event(e.what(), base + pos);
                else warning_(std::string(e.what()) + " at byte " + std::to_string(base + pos));
            }
            ++result_.packets;
            pos += 4 + length;
        }
        size -= pos; base += pos;
        if (eof) break;
        if (result_.bytes >= limits.bytes || (limits.stop && limits.stop())) return std::move(result_);
        if (size) std::memmove(buffer.data(), buffer.data() + pos, size);
        // Resynchronization may retain up to three maximum-size TLV packets.
        if (buffer.size() < size + block) buffer.resize(size + block);
        const auto request = static_cast<size_t>(std::min<uint64_t>(block, limits.bytes - result_.bytes));
        const size_t got = input.read({buffer.data() + size, request});
        result_.bytes += got; size += got; eof = input.eof();
        if (limits.on_progress) limits.on_progress(result_.bytes);
    }
    if (size && options_.check) options_.check->event("TLV_TRAILING_BYTES", base, -1, false);
    else if (size) warning_("Incomplete trailing TLV packet ignored");
    for (const auto& [id, flow] : flows_) {
        (void)id;
        for (const auto& [pid, unit] : flow.captions)
            if (!unit.data.empty()) {
                if (options_.check) options_.check->event("MMT_TRAILING_FRAGMENT", unit.time.offset, pid, false);
                else warning_(std::string("Incomplete trailing MMTS ") + (media_ ? "MFU" : "subtitle") +
                              " on packet ID " + std::to_string(pid));
            }
    }
    return std::move(result_);
}

uint32_t Parser::bind_context(uint16_t cid, const std::string& address) {
    // Before its first full header a CID doubles as a provisional flow ID.
    const bool first_header = !contexts_.contains(cid);
    auto [endpoint, added] = addresses_.try_emplace(address, first_header ? cid : next_flow_);
    if (added && !first_header) ++next_flow_;
    const auto provisional = flows_.find(cid);
    if (first_header && provisional != flows_.end() && endpoint->second != cid) {
        auto& from = provisional->second;
        auto& to = flows_[endpoint->second];
        // Preserve the selected origin but unwrap future packets from the most recent observation.
        if (to.first) {
            const bool keep_from = selected_flow_ == cid || (selected_flow_ != endpoint->second &&
                                                            from.first_offset < to.first_offset);
            const auto& origin = keep_from ? from : to;
            const auto& latest = from.last_offset > to.last_offset ? from : to;
            Time clock = *latest.clock;
            if (&origin != &latest) {
                // Match epochs using the closest observations in file order.
                constexpr Time period = 65536LL * 1000000;
                uint64_t nearest = UINT64_MAX;
                Time difference = 0;
                for (auto [a, t] : {std::pair{origin.first_offset, *origin.first}, {origin.last_offset, *origin.clock}})
                    for (auto [b, u] : {std::pair{latest.first_offset, *latest.first}, {latest.last_offset, *latest.clock}}) {
                        const auto distance = a > b ? a - b : b - a;
                        if (distance < nearest) { nearest = distance; difference = t - u; }
                    }
                clock += (difference + (difference < 0 ? -period / 2 : period / 2)) / period * period;
            }
            to.first = origin.first; to.first_offset = origin.first_offset;
            to.clock = clock; to.last_offset = latest.last_offset;
        } else {
            to.first = from.first; to.clock = from.clock;
            to.first_offset = from.first_offset; to.last_offset = from.last_offset;
        }
        if (selected_flow_ == cid) {
            selected_flow_ = endpoint->second;
            if (!options_.check) {
                to.captions = std::move(from.captions);
                to.last_sequence = std::move(from.last_sequence);
            }
        }
        if (options_.check) {
            // The same endpoint may have been seen as both IP and provisional HCIP.
            for (const auto& [pid, seq] : from.last_sequence)
                if (!to.last_sequence.contains(pid) || int32_t(seq - to.last_sequence[pid]) > 0) {
                    to.last_sequence[pid] = seq;
                    to.captions[pid] = std::move(from.captions[pid]);
                }
        }
        for (auto& [pid, unit] : from.messages) {
            auto& other = to.messages[pid];
            if (!unit.data.empty() && (other.data.empty() || int32_t(unit.sequence - other.sequence) > 0))
                other = std::move(unit);
        }
        flows_.erase(provisional);
    }
    contexts_[cid] = endpoint->second;
    return endpoint->second;
}

void Parser::tlv(unsigned type, Bytes b, uint64_t offset) {
    uint32_t flow_id;
    if (type == 3) {
        Reader r{b}; const auto cid = r.u16() >> 4; const auto header = r.u8();
        if (header == 0x60) {
            const auto ip = r.take(38), ports = r.take(4);
            if ((ip[0] >> 4) != 6 || ip[4] != 17) throw Unsupported("Unsupported compressed IPv6 header");
            std::string address(reinterpret_cast<const char*>(ip.data() + 6), 32);
            address.append(reinterpret_cast<const char*>(ports.data()), ports.size());
            flow_id = bind_context(cid, address);
        } else if (header == 0x61) {
            const auto context = contexts_.find(cid);
            flow_id = context == contexts_.end() ? cid : context->second;
        } else throw Unsupported("Unsupported compressed IPv4 header (HCIP 0x20/0x21)");
        b = r.bytes;
    } else if (type == 1 || type == 2) {
        Reader r{b}; std::string address;
        if (type == 1) {
            auto ip = r.take(20);
            if ((ip[0] >> 4) != 4 || (ip[0] & 15) < 5) throw Invalid("Invalid IPv4 header");
            if (ip[9] != 17 || (be16(ip, 6) & 0x3fff)) return;
            const size_t length = be16(ip, 2);
            if (length < 20 || length > b.size()) throw Invalid("Invalid IPv4 length");
            r.bytes = b.subspan(20, length - 20); r.take((ip[0] & 15) * 4 - 20);
            address.assign(reinterpret_cast<const char*>(ip.data() + 12), 8);
        } else {
            const auto ip = r.take(40);
            if ((ip[0] >> 4) != 6) throw Invalid("Invalid IPv6 header");
            const auto length = be16(ip, 4); r.bytes = r.take(length);
            unsigned next = ip[6];
            // Hop-by-hop, routing and destination-options headers may precede UDP.
            while (next == 0 || next == 43 || next == 60) {
                auto ext = r.take(2); next = ext[0]; r.take((ext[1] + 1) * 8 - 2);
            }
            if (next != 17) return; // Fragmented IP and non-UDP traffic are not subtitle packets.
            address.assign(reinterpret_cast<const char*>(ip.data() + 8), 32);
        }
        auto udp = r.take(8); const auto length = be16(udp, 4);
        if (length < 8) throw Invalid("Invalid UDP length");
        b = r.take(length - 8);
        if (be16(udp, 2) == 123) return; // NTP service, not MMTP.
        address.append(reinterpret_cast<const char*>(udp.data()), 4);
        auto [it, added] = addresses_.try_emplace(address, next_flow_);
        if (added) ++next_flow_;
        flow_id = it->second;
    } else return; // TLV-SI and null packets.
    mmtp(flow_id, b, offset);
}

void Parser::mmtp(uint32_t flow_id, Bytes b, uint64_t offset) {
    Reader r{b}; const auto flags = r.u8(), type = r.u8() & 63;
    if ((flags >> 6) != 0 || ((flags >> 3) & 3) >= 2) return;
    const auto pid = r.u16(); const auto stamp = r.u32(), sequence = r.u32();
    if (flags & 32) r.take(4);
    bool scrambled = false;
    if (flags & 2) {
        const auto extension = r.u16(); Reader ext{r.sized16()};
        if (extension == 0) while (!ext.bytes.empty()) {
            const auto tag = ext.u16(); auto data = ext.sized16();
            if ((tag & 0x7fff) == 1 && !data.empty() && (data[0] & 0x18)) scrambled = true;
            if (tag & 0x8000) break;
        }
    }
    auto& flow = flows_[flow_id];
    const Time clock = unwrap_time(stamp, uint64_t{1} << 32, 65536, flow.clock);
    if (!flow.first) { flow.first = clock; flow.first_offset = offset; }
    flow.clock = clock;
    flow.last_offset = offset;
    if (auto* check = options_.check) {
        auto [it, first] = flow.last_sequence.try_emplace(pid, sequence);
        if (!first) {
            const uint32_t step = sequence - it->second;
            if (step == 0) { check->event("MMT_DUPLICATE", offset, pid, false); return; }
            if (step > 0x80000000u) { check->event("MMT_OUT_OF_ORDER", offset, pid); return; }
            if (step != 1) {
                check->event("MMT_SEQUENCE_GAP", offset, pid);
                flow.captions.erase(pid);
                flow.messages.erase(pid);
            }
            it->second = sequence;
        }
        PacketTime time{};
        time.offset = offset;
        if (scrambled) { check->event("MMT_SCRAMBLED", offset, pid, false); flow.captions.erase(pid); }
        else if (type == 0) mpu(flow, pid, r.bytes, sequence, time);
        else if (type == 2) signaling(flow_id, pid, r.bytes, sequence);
        return;
    }
    if (selected_flow_ == flow_id) result_.end = clock;
    if (type == 2) {
        if (!scrambled) signaling(flow_id, pid, r.bytes, sequence);
    } else if (type == 0 && selected_flow_ == flow_id) {
        const auto asset = assets_.find(pid);
        if (media_) {
            if (asset == assets_.end() || !media_->selected(pid)) return;
        } else if (options_.pid ? pid != *options_.pid : asset == assets_.end() || asset->second.info.asset_type != "stpp") return;
        if (scrambled) {
            flow.captions.erase(pid);
            flow.last_sequence.erase(pid);
            if (media_ && media_->reset) media_->reset(pid);
            warning_(std::string(media_ ? "Scrambled MMTS payload" : "Scrambled MMTS subtitle") +
                     " skipped on packet ID " + std::to_string(pid));
            return;
        }
        PacketTime time;
        time.offset = offset; time.pts = clock; time.origin = result_.origin;
        try {
            mpu(flow, pid, r.bytes, sequence, time);
        } catch (const Invalid&) {
            flow.captions.erase(pid);
            if (media_ && media_->reset) media_->reset(pid);
            throw;
        }
    }
}

void Parser::signaling(uint32_t flow_id, uint16_t pid, Bytes b, uint32_t sequence) {
    Reader r{b}; const auto flags = r.u8(), part = flags >> 6; r.u8();
    auto& flow = flows_[flow_id];
    // Only PA messages can describe subtitle assets; do not assemble EIT or application data.
    auto old = flow.messages.find(pid);
    if (part < 2 && !(flags & 1) && (r.bytes.size() < 2 || be16(r.bytes, 0) != 0)) return;
    if (part >= 2 && old == flow.messages.end()) return;
    if (flags & 1) {
        if (part) throw Invalid("Fragmented aggregate signaling message");
        while (!r.bytes.empty()) {
            const auto length = flags & 2 ? r.u32() : r.u16();
            message(flow_id, r.take(length));
        }
        return;
    }
    auto& unit = flow.messages[pid];
    if (sequence == unit.sequence && !unit.data.empty()) return;
    if (unit.append(r.bytes, part, sequence)) {
        auto data = std::move(unit.data); flow.messages.erase(pid);
        message(flow_id, data);
    }
}

void Parser::message(uint32_t flow_id, Bytes b) {
    Reader r{b}; if (r.u16() != 0) return; // PA message
    r.u8(); const auto length = r.u32(); r.bytes = r.take(length);
    const auto count = r.u8(); r.take(count * 4); // optional table directory
    while (!r.bytes.empty()) {
        const auto id = r.u8(); r.u8(); const auto table = r.sized16();
        if (id == 0x20) mpt(flow_id, table);
        else if (id >= 0x11 && id <= 0x1f) throw Unsupported("Subset MPT is not supported");
    }
}

void Parser::mpt(uint32_t flow_id, Bytes b) {
    Reader r{b}; r.u8(); const auto package = r.sized8();
    if (package.size() < 2) throw Invalid("Invalid MMT package ID");
    const auto service = be16(package, package.size() - 2);
    result_.services.insert(service);
    if (options_.service && service != *options_.service) return;
    if (selected_flow_ && (flow_id != *selected_flow_ || service != result_.service)) return;
    r.sized16(); const auto count = r.u8();
    std::map<uint16_t, Asset> assets;
    std::vector<StreamInfo> declared;
    const Time clock = *flows_[flow_id].clock;
    auto epoch = ntp_epoch_;
    for (unsigned i = 0; i < count; ++i) {
        if (r.u8() != 0) throw Unsupported("Unsupported MMT asset identifier");
        Asset asset; asset.id_scheme = r.u32();
        const auto id = r.sized8(); asset.id.assign(id.begin(), id.end());
        const auto type = r.take(4);
        asset.info.asset_type.assign(reinterpret_cast<const char*>(type.data()), 4);
        if (r.u8() & 1) throw Unsupported("MMT asset clock relation is not supported");
        const auto locations = r.u8(); std::vector<uint16_t> pids;
        for (unsigned j = 0; j < locations; ++j) {
            switch (r.u8()) {
            case 0: pids.push_back(r.u16()); break;
            case 1: r.take(10); r.take(2); break; // assets in another IP flow are not selected
            case 2: r.take(34); r.take(2); break;
            case 3: r.take(6); break;
            case 4: r.take(36); break;
            case 5: r.sized8(); break;
            default: throw Unsupported("Unsupported MMT asset location");
            }
        }
        Reader descriptors{r.sized16()};
        while (!descriptors.bytes.empty()) {
            const auto tag = descriptors.u16(); Reader d{descriptors.sized8()};
            if (tag == 1) {
                while (!d.bytes.empty()) {
                    const auto mpu = d.u32();
                    const Time stamp = ntp_time(d.take(8));
                    asset.timestamps[mpu] = stamp;
                    if (!epoch && !pids.empty()) epoch = ntp_near(clock, stamp, short_ntp_period) - clock;
                }
            } else if (tag == 0x8026 && media_ && ((media_->timed_unit && asset.info.asset_type == "mp4a") ||
                       (media_->video_mfu && asset.info.asset_type == "hev1"))) {
                try { asset.au_schedule.merge(au_schedule(d, asset.info.asset_type == "hev1")); }
                catch (const Invalid&) { warning_("Ignoring truncated MMTS AU timing descriptor"); }
            } else if (tag == 0x8011) asset.info.component_tag = d.u16();
            else if (tag == 0x8020) {
                asset.info.data_component = d.u16();
                if (asset.info.data_component == 0x20 && !d.bytes.empty()) {
                    d.u8(); const auto info = d.u8(); d.take(3); d.u8();
                    asset.timing.mode = d.u8() >> 4; asset.timing.compression = d.u8() & 15;
                    if (info & 8) asset.timing.start_mpu = d.u32();
                    if (asset.timing.mode == 2) { asset.timing.reference = ntp_time(d.take(8)); d.u8(); }
                }
            }
        }
        for (auto pid : pids) {
            auto entry = asset; entry.info.pid = pid;
            if (const auto old = assets_.find(pid); old != assets_.end() && entry.same_asset(old->second)) {
                // A programme's next reference may be announced before its first MPU.
                if (entry.timing.start_mpu) {
                    entry.previous_timing = entry.timing.start_mpu == old->second.timing.start_mpu ?
                        old->second.previous_timing : std::optional<TimingInfo>(old->second.timing);
                }
                // Keep this announcement even when the MPU sequence wraps through zero.
                auto remember = [](auto& current, const auto& previous) {
                    auto it = current.empty() ? previous.end() : previous.lower_bound(current.begin()->first);
                    for (size_t n = 0; n < previous.size() && current.size() < 64; ++n) {
                        if (it == previous.begin()) it = previous.end();
                        current.insert(*--it);
                    }
                };
                remember(entry.timestamps, old->second.timestamps);
                remember(entry.au_schedule, old->second.au_schedule);
            }
            const auto [it, inserted] = assets.emplace(pid, std::move(entry));
            if (media_ && inserted) declared.push_back(it->second.info);
        }
    }
    selected_flow_ = flow_id; result_.service = service;
    ntp_epoch_ = epoch;
    result_.origin = flows_[flow_id].first; result_.end = clock;
    if (media_) {
        auto& flow = flows_[flow_id];
        for (const auto& [pid, old] : assets_) {
            const auto it = assets.find(pid);
            if (it == assets.end() || !it->second.same_asset(old)) {
                if (media_->reset) media_->reset(pid);
                flow.captions.erase(pid);
                flow.last_sequence.erase(pid);
            }
        }
    }
    assets_ = std::move(assets);
    if (media_) {
        result_.streams = std::move(declared);
        media_->catalog(result_.streams);
    } else {
        result_.streams.clear();
        for (const auto& [pid, asset] : assets_) { (void)pid; result_.streams.push_back(asset.info); }
    }
}

void Parser::mpu(Flow& flow, uint16_t pid, Bytes b, uint32_t sequence, PacketTime time) {
    auto previous = flow.last_sequence.find(pid);
    if (!options_.check && previous != flow.last_sequence.end() && previous->second == sequence) return;
    if (media_ && previous != flow.last_sequence.end() && sequence != previous->second + 1) {
        flow.captions.erase(pid);
        if (media_->reset) media_->reset(pid);
        warning_("MMTP sequence gap on packet ID " + std::to_string(pid) + " at byte " + std::to_string(time.offset));
    }
    flow.last_sequence[pid] = sequence;
    Reader r{b}; r.bytes = r.sized16();
    const auto flags = r.u8(); r.u8(); const auto mpu_sequence = r.u32();
    if ((flags >> 4) != 2 || !(flags & 8)) return;
    const auto part = (flags >> 1) & 3;
    auto& unit = flow.captions[pid];
    auto break_audio = [&] {
        if (unit.audio_mpu || (media_ && media_->video_mfu && unit.seen_start)) {
            unit.audio_mpu.reset();
            unit.undated_units.clear();
            if (media_->reset) media_->reset(pid);
        }
    };
    auto data_unit = [&](Bytes bytes) {
        Reader d{bytes}; const auto movie = d.u32(), sample = d.u32(), offset = d.u32(); d.take(2);
        // A recording can start in the middle of a large video MFU.
        if ((media_ || options_.check) && part >= 2 && unit.data.empty()) {
            break_audio();
            if (options_.check && unit.seen_start) {
                options_.check->event("MMT_ORPHAN_FRAGMENT", time.offset, pid);
                unit.seen_start = false;
            }
            return;
        }
        if (part < 2) {
            unit.seen_start = true;
            if (!unit.data.empty()) break_audio();
            if (!unit.data.empty() && options_.check)
                options_.check->event("MMT_FRAGMENT_INCOMPLETE", time.offset, pid);
            else if (!unit.data.empty())
                warning_(std::string(media_ ? "New MFU replaced an incomplete MMTS MFU" :
                        "New subtitle unit replaced an incomplete MMTS subtitle") + " on packet ID " + std::to_string(pid));
            unit.mpu = mpu_sequence; unit.movie = movie; unit.sample = sample; unit.time = time;
            unit.first_offset = offset; unit.fixed_offsets.reset();
        } else if (mpu_sequence != unit.mpu || movie != unit.movie || sample != unit.sample ||
                   !unit.accepts_offset(offset)) {
            unit.clear();
            break_audio();
            if (options_.check) options_.check->event("MMT_FRAGMENT_MISMATCH", time.offset, pid);
            else warning_(media_ ? "Mismatched MMTS MFU fragments discarded" :
                                  "Mismatched MMTS subtitle fragments discarded"); return;
        }
        const bool was_pending = !unit.data.empty();
        if (unit.append(d.bytes, part, sequence)) {
            auto data = std::move(unit.data); unit.clear();
            if (options_.check) return;
            if (media_ && media_->timed_unit && assets_.at(pid).info.asset_type == "mp4a")
                audio_unit(pid, unit, data);
            else if (media_ && media_->video_mfu && assets_.at(pid).info.asset_type == "hev1") {
                const auto& asset = assets_.at(pid);
                MmtVideoClock clock{unit.mpu, {}, {}};
                if (const auto it = asset.timestamps.find(unit.mpu); it != asset.timestamps.end() && ntp_epoch_)
                    clock.base = ntp_near(it->second - *ntp_epoch_, *unit.time.pts, long_ntp_period);
                if (const auto it = asset.au_schedule.find(unit.mpu); it != asset.au_schedule.end())
                    clock.presentation_offsets = it->second.offsets;
                media_->video_mfu(pid, data, unit.time.offset, clock);
            } else if (media_) media_->unit(pid, data);
            else caption(pid, mpu_sequence, data, unit.time);
        } else if (part >= 2 && was_pending && unit.data.empty()) warning_("Missing MMTS subtitle fragment; unit discarded");
    };
    try {
        if (flags & 1) {
            if (part) throw Invalid("Fragmented aggregate MPU");
            while (!r.bytes.empty()) data_unit(r.sized16());
        } else data_unit(r.bytes);
    } catch (const Invalid&) { unit.clear(); throw; }
}

void Parser::audio_unit(uint16_t pid, Fragments& unit, Bytes data) {
    auto time = unit.time;
    const auto clock = *time.pts;
    time.pts.reset(); // The MMTP delivery time only selects an NTP wrap cycle.
    const auto& asset = assets_.at(pid);
    auto locate_tail = [&] {
        if (unit.undated_units.empty()) return;
        const auto table = asset.au_schedule.find(*unit.audio_mpu);
        const auto stamp = asset.timestamps.find(*unit.audio_mpu);
        if (table == asset.au_schedule.end() || stamp == asset.timestamps.end()) return;
        const auto& offsets = table->second.offsets;
        if (unit.audio_units > offsets.size()) return;
        const auto skipped = offsets.size() - unit.audio_units;
        const auto base = ntp_near(stamp->second - *ntp_epoch_, clock, long_ntp_period);
        for (const auto& [i, pts] : unit.undated_units)
            if (auto delta = offsets[skipped + i]) *pts = base + *delta;
    };
    if (unit.audio_mpu != unit.mpu) {
        unit.audio_from_start = unit.audio_mpu && unit.mpu == *unit.audio_mpu + 1;
        if (unit.audio_from_start) locate_tail();
        time.restart_audio_clock = unit.audio_mpu && !unit.audio_from_start;
        unit.undated_units.clear();
        unit.audio_mpu = unit.mpu;
        unit.audio_units = 0;
    }
    const auto index = unit.audio_units++;
    const auto schedule = asset.au_schedule.find(unit.mpu);
    const auto stamp = asset.timestamps.find(unit.mpu);
    // Broadcast recordings can set sample_number to zero on every AU. An observed
    // boundary or receipt of all declared AUs establishes the ordinal.
    if (schedule != asset.au_schedule.end()) {
        time.use_audio_frame_duration = !schedule->second.explicit_intervals;
        const auto count = schedule->second.offsets.size();
        if (!unit.audio_from_start && unit.audio_units == count) {
            locate_tail();
            unit.undated_units.clear();
            unit.audio_from_start = true;
        } else if (!unit.audio_from_start && unit.audio_units < count && ntp_epoch_ && stamp != asset.timestamps.end()) {
            // At most one descriptor's AU count (eight bits). Payload is delivered immediately.
            auto pts = std::make_shared<std::optional<Time>>();
            unit.undated_units.emplace_back(index, pts);
            time.deferred_audio_pts = std::move(pts);
        }
    }
    if (unit.audio_from_start && ntp_epoch_ && stamp != asset.timestamps.end()) {
        std::optional<Time> offset;
        if (index == 0) offset = 0;
        if (schedule != asset.au_schedule.end() && index < schedule->second.offsets.size())
            offset = schedule->second.offsets[index];
        if (offset) time.pts = ntp_near(stamp->second - *ntp_epoch_, clock, long_ntp_period) + *offset;
    }
    media_->timed_unit(pid, data, time);
}

void Parser::caption(uint16_t pid, uint32_t sequence, Bytes b, PacketTime time) {
    Reader r{b}; r.u8(); r.u8(); const auto subsample = r.u8(), last = r.u8(), flags = r.u8();
    if (subsample > last) throw Invalid("Invalid MMTS subtitle sample header");
    const auto length = flags & 8 ? r.u32() : r.u16();
    if (subsample == 0 && last > 0 && (flags & 4)) r.take(last * ((flags & 8) ? 5 : 3));
    const auto data = r.take(length);
    if (!r.bytes.empty()) throw Invalid("Invalid MMTS subtitle sample length");
    if (subsample != 0 || (flags >> 4) != 0) return; // Only the TTML document, not PNG/font/audio resources.
    CaptionPacket packet{pid, data, time}; packet.mpu_sequence = sequence;
    if (const auto it = assets_.find(pid); it != assets_.end()) {
        const auto& asset = it->second; packet.data_component = asset.info.data_component;
        auto timing = asset.timing;
        if (timing.start_mpu && static_cast<int32_t>(sequence - *timing.start_mpu) < 0)
            timing = asset.previous_timing.value_or(TimingInfo{});
        if (timing.compression) throw Invalid("EXI-compressed TTML is not supported");
        const auto stamp = asset.timestamps.find(sequence);
        if (stamp != asset.timestamps.end() && ntp_epoch_)
            packet.time.pts = ntp_near(stamp->second - *ntp_epoch_, *time.pts, long_ntp_period);
        if (timing.mode == 2 && timing.reference) {
            if (ntp_epoch_) packet.ttml_reference = ntp_near(*timing.reference - *ntp_epoch_, *time.pts, long_ntp_period);
            else packet.unresolved_ntp_reference = timing.reference;
        } else if (timing.mode == 3) { packet.ttml_reference = packet.time.pts; packet.per_mpu_timing = true; }
        else if (timing.mode == 8 || timing.mode == 15) packet.per_mpu_timing = true;
    }
    callback_(packet);
}
} // namespace

bool probe_mmts(Bytes bytes) {
    for (size_t i = 0; i < std::min<size_t>(bytes.size(), 65536); ++i)
        if (sync_at(bytes.subspan(i))) return true;
    return false;
}

MmtsResult read_mmts(InputReader& input, Bytes initial, const TransportOptions& options,
                     Warning warning, std::function<void(const CaptionPacket&)> on_caption,
                     ElementaryConsumer* media, const ReadLimits& limits) {
    return Parser(options, std::move(warning), std::move(on_caption), media).read(input, initial, limits);
}
} // namespace ts_tools
