#pragma once
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace ts_tools {
std::string utf8(const std::filesystem::path& path);
std::filesystem::path path_from_utf8(const std::string& text);
unsigned number(std::string_view text, unsigned maximum);
bool same_path(const std::filesystem::path& a, const std::filesystem::path& b);

class OutputFile {
public:
    explicit OutputFile(std::filesystem::path destination);
    ~OutputFile();
    void commit();
    std::ofstream stream;
private:
    std::filesystem::path destination_, directory_, temporary_;
};

using Command = int (*)(const std::vector<std::string>&);
#ifdef _WIN32
int cli_main(int argc, wchar_t** argv, Command run);
#define TS_TOOLS_MAIN(run) int wmain(int argc, wchar_t** argv) { return ts_tools::cli_main(argc, argv, run); }
#else
int cli_main(int argc, char** argv, Command run);
#define TS_TOOLS_MAIN(run) int main(int argc, char** argv) { return ts_tools::cli_main(argc, argv, run); }
#endif
}
