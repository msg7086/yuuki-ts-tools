#include "check.hpp"
#include "cli_io.hpp"
#include <algorithm>

namespace ts_tools {
namespace {
bool valid_adaptation(Bytes field) {
    if (field.empty()) return true;
    const unsigned flags = field[0];
    size_t used = 1 + ((flags & 0x10) ? 6 : 0) + ((flags & 8) ? 6 : 0) + ((flags & 4) ? 1 : 0);
    for (unsigned bit : {2u, 1u}) {
        if (!(flags & bit)) continue;
        if (used >= field.size()) return false;
        used += 1 + field[used];
    }
    return used <= field.size();
}
}
void StreamCheck::event(const char* name, uint64_t offset, int pid, bool error) {
    if (offset < report_from_) return;
    if (error) ++errors_;
    if (++counts_[name] <= 12) {
        if (!heading_.empty()) { log_ << heading_ << '\n'; heading_.clear(); }
        if (error) log_ << DiagnosticLabel{name};
        else log_ << name;
        log_ << " at byte " << offset;
        if (pid >= 0) log_ << " PID 0x" << std::hex << pid << std::dec;
        if (files_) log_ << files_->location(offset);
        log_ << '\n';
    }
}

bool StreamCheck::summary(std::ostream& out) const {
    out << "Check: ";
    if (errors_) out << DiagnosticLabel{std::to_string(errors_) + " error(s)"};
    else out << "0 error(s)";
    for (const auto& [name, count] : counts_) out << "  " << name << '=' << count;
    out << '\n';
    return errors_ != 0;
}

void StreamCheck::reset() { pids_.clear(); }

void StreamCheck::packet(Demuxer& reader, Bytes b, uint64_t offset) {
    const uint16_t pid = ((b[1] & 31) << 8) | b[2];
    const unsigned afc = (b[3] >> 4) & 3;
    auto& state = pids_[pid];
    auto invalidate = [&] {
        if (auto it = reader.assembly_.find(pid); it != reader.assembly_.end()) it->second.clear();
    };
    if (b[1] & 0x80) {
        event("TS_TEI", offset, pid);
        invalidate();
        state = {};
        return;
    }
    if (!afc || (afc == 2 && b[4] != 183) || (afc == 3 && b[4] > 182)) {
        event("TS_ADAPTATION_LENGTH", offset, pid);
        invalidate();
        state = {};
        return;
    }
    const bool payload = afc & 1;
    const unsigned flags = (afc & 2) && b[4] ? b[5] : 0;
    if ((afc & 2) && !valid_adaptation(b.subspan(5, b[4]))) {
        event("TS_ADAPTATION_LENGTH", offset, pid);
        invalidate();
        state = {};
        return;
    }
    if (pid == 0x1fff) return;
    const int cc = b[3] & 15;
    const bool same = cc == state.cc && payload && state.last[0] == 0x47 &&
        std::equal(b.begin(), b.begin() + 6, state.last.begin()) &&
        std::equal(b.begin() + ((flags & 0x10) ? 12 : 6), b.end(),
                   state.last.begin() + ((flags & 0x10) ? 12 : 6));
    if (same && !state.repeated) {
        state.repeated = true;
        event("TS_DUPLICATE", offset, pid, false);
        return;
    }
    if (same && state.repeated) {
        event("TS_EXCESS_DUPLICATE", offset, pid);
        return;
    }
    if (flags & 0x80) {
        event("TS_DECLARED_DISCONTINUITY", offset, pid, false);
        invalidate();
    } else if (state.cc >= 0 && cc != ((state.cc + int(payload)) & 15)) {
        event("TS_CC_MISMATCH", offset, pid);
        invalidate();
    }
    state.cc = cc;
    state.repeated = same;
    if (payload) std::copy(b.begin(), b.end(), state.last.begin());
    else state.last[0] = 0;
    const auto kind = reader.kinds_[pid];
    if (!payload || kind == Demuxer::Kind::skip) return;
    if (b[3] & 0xc0) {
        invalidate();
        event("TS_SCRAMBLED_PAYLOAD", offset, pid, false);
        return;
    }
    auto data = b.subspan(afc & 2 ? 5 + b[4] : 4);
    const bool start = b[1] & 0x40;
    auto& unit = reader.assembly_[pid];
    reader.check_pid_ = pid;
    reader.check_offset_ = offset;
    if (kind == Demuxer::Kind::section) reader.section_bytes(pid, unit, data, start);
    else {
        PacketTime time{};
        time.offset = offset;
        reader.pes_bytes(pid, unit, data, start, time);
    }
}
}
