#include "cli_io.hpp"
#include <charconv>
#include <chrono>
#include <iostream>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif


namespace ts_tools {
namespace fs = std::filesystem;
std::string utf8(const fs::path& path) {
    const auto value = path.u8string();
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}
fs::path path_from_utf8(const std::string& text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}
unsigned number(std::string_view text, unsigned maximum) {
    unsigned result = 0;
    int base = 10;
    if (text.starts_with("0x") || text.starts_with("0X")) { text.remove_prefix(2); base = 16; }
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result, base);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || result > maximum)
        throw std::runtime_error("Invalid numeric argument");
    return result;
}
bool same_path(const fs::path& a, const fs::path& b) {
    if (fs::exists(a) && fs::exists(b) && fs::equivalent(a, b)) return true;
    const auto left = fs::weakly_canonical(fs::absolute(a));
    const auto right = fs::weakly_canonical(fs::absolute(b));
#ifdef _WIN32
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
#else
    return left == right;
#endif
}


OutputFile::OutputFile(fs::path destination) : destination_(std::move(destination)) {
    // Reserve the staging name atomically even for concurrent invocations.
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (;;) {
        directory_ = destination_;
        directory_ += ".part-" + std::to_string(stamp++);
        if (fs::create_directory(directory_)) break;
    }
    temporary_ = directory_ / "output";
    stream.open(temporary_, std::ios::binary);
    if (!stream) {
        fs::remove(directory_);
        throw std::runtime_error("Cannot create output: " + utf8(destination_));
    }
}
OutputFile::~OutputFile() {
    stream.close();
    std::error_code ignored;
    fs::remove(temporary_, ignored);
    fs::remove(directory_, ignored);
}
void OutputFile::commit() {
    stream.flush();
    if (!stream) throw std::runtime_error("Output flush failed");
    stream.close();
    if (stream.fail()) throw std::runtime_error("Output close failed");
#ifdef _WIN32
    if (!MoveFileExW(temporary_.c_str(), destination_.c_str(), MOVEFILE_REPLACE_EXISTING))
        throw std::runtime_error("Cannot publish output, Windows error " + std::to_string(GetLastError()));
#else
    fs::rename(temporary_, destination_);
#endif
}
static int guarded_cli(const std::vector<std::string>& args, Command run) {
    try { return run(args); }
    catch (const std::exception& e) { std::cerr << "error: " << e.what() << '\n'; return 1; }
}
#ifdef _WIN32
int cli_main(int argc, wchar_t** argv, Command run) {
    // Paths and messages use UTF-8; redirected output keeps those bytes unchanged.
    DWORD console_mode = 0;
    const bool console_output = GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &console_mode)
                             || GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &console_mode);
    const UINT previous_code_page = console_output ? GetConsoleOutputCP() : 0;
    if (previous_code_page) SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) args.push_back(utf8(fs::path(argv[i])));
    const int result = guarded_cli(args, run);
    std::cout.flush();
    std::cerr.flush();
    if (previous_code_page) SetConsoleOutputCP(previous_code_page);
    return result;
}
#else
int cli_main(int argc, char** argv, Command run) { return guarded_cli({argv, argv + argc}, run); }
#endif

} // namespace ts_tools
