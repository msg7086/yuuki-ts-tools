#include "input_files.hpp"
#include "cli_io.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace ts_tools {
namespace fs = std::filesystem;

InputFiles::InputFiles(const fs::path& path) : paths_{path} {}

InputFiles::InputFiles(const fs::path& path, uint64_t begin, uint64_t end)
    : paths_{path}, begin_(begin), end_(end) {
    if (begin > end) throw std::runtime_error("Invalid input byte interval");
}

InputFiles::InputFiles(std::vector<fs::path> paths) : paths_(std::move(paths)) {
    if (paths_.empty()) throw std::runtime_error("Missing input");
    uint64_t end = 0;
    for (const auto& path : paths_) {
        if (!fs::is_regular_file(path)) throw std::runtime_error("Missing input file: " + utf8(path));
        if (joined()) {
            const auto size = fs::file_size(path);
            if (size > std::numeric_limits<uint64_t>::max() - end) throw std::runtime_error("Joined input too large");
            ends_.push_back(end += size);
        }
    }
}

bool InputFiles::contains(const fs::path& path) const {
    return std::any_of(paths_.begin(), paths_.end(), [&](const auto& member) { return same_path(member, path); });
}

uint64_t InputFiles::total_size() const {
    if (joined()) return ends_.empty() ? 0 : ends_.back();
    const auto size = fs::file_size(paths_.front());
    const uint64_t bounded = std::min<uint64_t>(size, end_);
    return bounded > begin_ ? bounded - begin_ : 0;
}

std::string InputFiles::location(uint64_t offset) const {
    if (!joined()) return {};
    const auto it = std::upper_bound(ends_.begin(), ends_.end(), offset);
    const size_t index = it == ends_.end() ? paths_.size() - 1 : size_t(it - ends_.begin());
    return " (" + utf8(paths_[index]) + " at byte " + std::to_string(offset - (index ? ends_[index - 1] : 0)) + ")";
}

size_t InputReader::read(std::span<uint8_t> dest) {
    size_t total = 0;
    while (!dest.empty() && part_ < files_.paths_.size()) {
        const auto& path = files_.paths_[part_];
        if (!file_.is_open()) {
            file_.open(path, std::ios::binary);
            if (files_.begin_) file_.seekg(static_cast<std::streamoff>(files_.begin_));
            if (!file_) throw std::runtime_error("Cannot open input file: " + utf8(path));
        }
        const auto request = std::min<uint64_t>(dest.size(), files_.end_ - files_.begin_ - offset_);
        file_.read(reinterpret_cast<char*>(dest.data()), static_cast<std::streamsize>(request));
        const size_t got = static_cast<size_t>(file_.gcount());
        if (file_.bad() || (file_.fail() && !file_.eof())) throw std::runtime_error("Input read failed: " + utf8(path));
        offset_ += got;
        if (files_.joined() && (offset_ > files_.ends_[part_] || (file_.eof() && offset_ != files_.ends_[part_])))
            throw std::runtime_error("Input size changed during scan: " + utf8(path));
        dest = dest.subspan(got);
        total += got;
        if (file_.eof() || offset_ == files_.end_ - files_.begin_) {
            file_.close();
            ++part_;
        }
    }
    return total;
}
}
