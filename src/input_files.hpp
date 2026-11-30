#pragma once
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace ts_tools {
class InputFiles {
public:
    InputFiles(const std::filesystem::path& path);
    explicit InputFiles(std::vector<std::filesystem::path> paths);
    const std::filesystem::path& first() const { return paths_.front(); }
    bool joined() const { return paths_.size() > 1; }
    bool contains(const std::filesystem::path& path) const;
    std::string location(uint64_t offset) const;
private:
    friend class InputReader;
    std::vector<std::filesystem::path> paths_;
    std::vector<uint64_t> ends_;
};

// Each scan reopens the parts and exposes only the final file's EOF to the parser.
class InputReader {
public:
    explicit InputReader(const InputFiles& files) : files_(files) {}
    size_t read(std::span<uint8_t> dest);
    bool eof() const { return part_ == files_.paths_.size(); }
private:
    const InputFiles& files_;
    std::ifstream file_;
    size_t part_ = 0;
    uint64_t offset_ = 0;
};
}
