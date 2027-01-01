#include "cli_io.hpp"
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif


namespace ts_tools {
namespace fs = std::filesystem;

namespace {
#ifdef _WIN32
struct ConsoleColor {
    HANDLE handle;
    DWORD initial_mode = 0;
    bool enabled = false, changed = false;

    explicit ConsoleColor(DWORD id) : handle(GetStdHandle(id)) {
        if (!GetConsoleMode(handle, &initial_mode)) return;
        const DWORD mode = initial_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
        if (mode != initial_mode) changed = SetConsoleMode(handle, mode) != 0;
        enabled = mode == initial_mode || changed;
    }
    ~ConsoleColor() { if (changed) SetConsoleMode(handle, initial_mode); }
};
#endif

bool uses_color(const std::ostream& out) {
    if (&out != &std::cout && &out != &std::cerr) return false;
    if (const char* no = std::getenv("NO_COLOR"); no && *no) return false;
    if (const char* term = std::getenv("TERM"); term && std::string_view(term) == "dumb") return false;
#ifdef _WIN32
    static const ConsoleColor output(STD_OUTPUT_HANDLE), error(STD_ERROR_HANDLE);
    return &out == &std::cout ? output.enabled : error.enabled;
#else
    return isatty(&out == &std::cout ? STDOUT_FILENO : STDERR_FILENO) != 0;
#endif
}
}

bool is_terminal(const std::ostream& out) {
    if (&out != &std::cout && &out != &std::cerr) return false;
#ifdef _WIN32
    DWORD mode = 0;
    return GetConsoleMode(GetStdHandle(&out == &std::cout ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE), &mode) != 0;
#else
    return isatty(&out == &std::cout ? STDOUT_FILENO : STDERR_FILENO) != 0;
#endif
}

std::ostream& operator<<(std::ostream& out, DiagnosticLabel label) {
    if (!uses_color(out)) return out << label.text;
    return out << (label.severity == Severity::error ? "\x1b[31m" : "\x1b[33m") << label.text << "\x1b[39m";
}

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
void OutputFile::seal() {
    if (!stream.is_open()) return;
    stream.flush();
    if (!stream) throw std::runtime_error("Output flush failed");
    stream.close();
    if (stream.fail()) throw std::runtime_error("Output close failed");
}
void OutputFile::commit() { commit(destination_); }
void OutputFile::commit(const fs::path& destination) {
    seal();
#ifdef _WIN32
    if (!MoveFileExW(temporary_.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING))
        throw std::runtime_error("Cannot publish output, Windows error " + std::to_string(GetLastError()));
#else
    fs::rename(temporary_, destination);
#endif
}
static int guarded_cli(const std::vector<std::string>& args, Command run) {
    try { return run(args); }
    catch (const std::exception& e) { std::cerr << error_label << ' ' << e.what() << '\n'; return 1; }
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
