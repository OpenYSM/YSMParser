#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>
#include "parsers/YSMParser.hpp"
#include "platform/PlatformCompat.hpp"
#include "CLI11.hpp"
#include <exception>
#include "parsers/exceptions/ParserException.hpp"
#include "algorithms/CryptoAlgorithms.hpp"
#include "writers/ProjectFolder.hpp"
#include "writers/YSMWriter.hpp"

namespace fs = std::filesystem;

#ifndef YSM_PARSER_VERSION
#define YSM_PARSER_VERSION "0.0.0-dev"
#endif

#if defined(__EMSCRIPTEN__)
#define YSM_WASM_TARGET 1
#else
#define YSM_WASM_TARGET 0
#endif

namespace {

constexpr std::chrono::milliseconds kRefreshInterval(120);
constexpr std::size_t kFallbackColumns = 80;
constexpr std::size_t kMinNameColumns = 12;
constexpr std::size_t kMaxNameColumns = 44;
constexpr std::size_t kRowFixedColumns = 33;
constexpr std::size_t kDetailIndent = 8;
constexpr std::size_t kSummaryListThreshold = 30;
constexpr std::size_t kMaxWarningsPerFile = 8;
constexpr std::size_t kMaxListedFailures = 20;
constexpr std::size_t kFallbackRows = 24;
constexpr std::size_t kMinCellColumns = 24;
constexpr std::size_t kPreferredCellColumns = 40;
constexpr std::size_t kMaxThreadRows = 12;
constexpr std::string_view kEraseLine = "\x1b[K";

struct FileTask {
    fs::path input_file;
    fs::path target_output;
    std::string relative_input;
    uintmax_t size_bytes = 0;
    bool size_known = false;
    bool is_folder = false;
};

struct ExportStats {
    std::size_t total = 0;
    std::map<std::string, std::size_t> groups;

    void add(const ExportStats& other) {
        total += other.total;
        for (const auto& [name, count] : other.groups) {
            groups[name] += count;
        }
    }
};

struct FileReport {
    bool success = false;
    std::string name;
    std::string kind;
    std::string size_text;
    uintmax_t size_bytes = 0;
    std::string error_message;
    std::vector<std::string> warnings;
    std::vector<std::string> notes;
    ExportStats exported;
    double parse_seconds = 0.0;
    double export_seconds = 0.0;
    double elapsed_seconds = 0.0;
};

enum class Tone { Plain, Dim, Accent, Strong, Good, Warn, Bad };

struct Span {
    Tone tone = Tone::Plain;
    std::string text;
    std::size_t column = 0;
};

using Line = std::vector<Span>;

struct Glyph {
    char32_t code = 0;
    std::size_t length = 1;
};

struct TextWidth {
    std::size_t columns = 0;
    bool uncertain = false;
};

Glyph next_glyph(std::string_view text, std::size_t offset) {
    const auto lead = static_cast<unsigned char>(text[offset]);
    std::size_t length = 1;
    char32_t code = lead;
    if (lead >= 0xF0) {
        length = 4;
        code = lead & 0x07u;
    }
    else if (lead >= 0xE0) {
        length = 3;
        code = lead & 0x0Fu;
    }
    else if (lead >= 0xC0) {
        length = 2;
        code = lead & 0x1Fu;
    }
    else if (lead >= 0x80) {
        return { 0xFFFD, 1 };
    }

    if (offset + length > text.size()) {
        return { 0xFFFD, 1 };
    }
    for (std::size_t index = 1; index < length; ++index) {
        const auto next = static_cast<unsigned char>(text[offset + index]);
        if ((next & 0xC0u) != 0x80u) {
            return { 0xFFFD, 1 };
        }
        code = (code << 6) | (next & 0x3Fu);
    }
    return { code, length };
}

bool is_wide_glyph(char32_t code) {
    return (code >= 0x1100 && code <= 0x115F) || (code >= 0x2E80 && code <= 0xA4CF) ||
        (code >= 0xAC00 && code <= 0xD7A3) || (code >= 0xF900 && code <= 0xFAFF) ||
        (code >= 0xFE30 && code <= 0xFE4F) || (code >= 0xFF00 && code <= 0xFF60) ||
        (code >= 0xFFE0 && code <= 0xFFE6) || (code >= 0x1F000 && code <= 0x1FAFF) ||
        (code >= 0x20000 && code <= 0x3FFFD);
}

bool is_uncertain_glyph(char32_t code) {
    return (code >= 0x00A1 && code <= 0x10FF) || (code >= 0x2000 && code <= 0x2E7F) ||
        (code >= 0xE000 && code <= 0xF8FF) || (code >= 0xFE00 && code <= 0xFE0F) ||
        (code >= 0xFFF0 && code <= 0xFFFF) || code >= 0x1F000;
}

TextWidth glyph_width(char32_t code) {
    if (is_uncertain_glyph(code)) {
        return { 2, true };
    }
    if (is_wide_glyph(code)) {
        return { 2, false };
    }
    return { 1, false };
}

TextWidth measure(std::string_view text) {
    TextWidth total;
    for (std::size_t offset = 0; offset < text.size();) {
        const Glyph glyph = next_glyph(text, offset);
        const TextWidth width = glyph_width(glyph.code);
        total.columns += width.columns;
        total.uncertain = total.uncertain || width.uncertain;
        offset += glyph.length;
    }
    return total;
}

std::string clean(std::string_view text) {
    std::string result(text);
    for (char& ch : result) {
        const auto value = static_cast<unsigned char>(ch);
        if (value < 0x20 || value == 0x7F) {
            ch = ' ';
        }
    }
    return result;
}

std::string fit(std::string_view text, std::size_t limit) {
    if (measure(text).columns <= limit) {
        return std::string(text);
    }
    if (limit <= 3) {
        return std::string(limit, '.');
    }

    std::string result;
    std::size_t used = 0;
    for (std::size_t offset = 0; offset < text.size();) {
        const Glyph glyph = next_glyph(text, offset);
        const std::size_t columns = glyph_width(glyph.code).columns;
        if (used + columns > limit - 3) {
            break;
        }
        result.append(text.substr(offset, glyph.length));
        used += columns;
        offset += glyph.length;
    }
    return result + "...";
}

std::string pad_right(std::string text, std::size_t width) {
    const std::size_t columns = measure(text).columns;
    if (columns < width) {
        text.append(width - columns, ' ');
    }
    return text;
}

std::string pad_left(std::string text, std::size_t width) {
    const std::size_t columns = measure(text).columns;
    if (columns < width) {
        text.insert(0, width - columns, ' ');
    }
    return text;
}

std::string to_lower_ascii(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return text;
}

std::string format_size(uintmax_t size_bytes) {
    static constexpr const char* kUnits[] = { "B", "KB", "MB", "GB", "TB" };

    double value = static_cast<double>(size_bytes);
    std::size_t unit_index = 0;

    while (value >= 1024.0 && unit_index + 1 < std::size(kUnits)) {
        value /= 1024.0;
        ++unit_index;
    }

    std::ostringstream oss;
    if (unit_index == 0) {
        oss << static_cast<uintmax_t>(value) << ' ' << kUnits[unit_index];
    }
    else {
        oss << std::fixed << std::setprecision(value >= 100.0 ? 0 : (value >= 10.0 ? 1 : 2))
            << value << ' ' << kUnits[unit_index];
    }
    return oss.str();
}

std::string format_file_rate(std::size_t files, double seconds) {
    const double rate = seconds > 0.0 ? static_cast<double>(files) / seconds : 0.0;
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(rate >= 100.0 ? 0 : 1) << rate << " files/s";
    return oss.str();
}

std::string format_byte_rate(uintmax_t bytes, double seconds) {
    const double rate = seconds > 0.0 ? static_cast<double>(bytes) / seconds : 0.0;
    return format_size(static_cast<uintmax_t>(rate)) + "/s";
}

std::string format_seconds(double seconds) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(seconds >= 10.0 ? 1 : 2) << seconds << 's';
    return oss.str();
}

std::string make_relative_utf8(const fs::path& path, const fs::path& base) {
    std::error_code ec;
    const fs::path relative_path = fs::relative(path, base, ec);
    return PathUtils::path_to_utf8(ec ? path : relative_path);
}

std::vector<FileTask> collect_file_tasks(const fs::path& input_root, const fs::path& output_root, OutputFormat format) {
    std::vector<FileTask> tasks;
    const fs::path output_extension = PathUtils::utf8_to_path(std::string(OutputFormats::extension(format)));

    auto output_for = [&](fs::path name) {
        if (!output_extension.empty()) {
            name += output_extension;
        }
        return output_root / name;
    };

    auto add_folder = [&](const fs::path& folder) {
        uintmax_t total = 0;
        bool known = true;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code status_ec;
            if (!it->is_regular_file(status_ec)) {
                continue;
            }
            std::error_code size_ec;
            const uintmax_t size = it->file_size(size_ec);
            if (size_ec) {
                known = false;
            }
            else {
                total += size;
            }
        }
        known = known && !ec;

        fs::path name = folder.filename();
        if (name.empty() || name == ".") {
            name = fs::absolute(folder).lexically_normal().parent_path().filename();
        }
        const std::string relative = folder == input_root ? PathUtils::path_to_utf8(name) : make_relative_utf8(folder, input_root);
        tasks.push_back(FileTask{ folder, output_for(name), relative, total, known, true });
    };

    if (ProjectFolder::detect(input_root)) {
        add_folder(input_root);
        return tasks;
    }

    for (auto it = fs::recursive_directory_iterator(input_root); it != fs::recursive_directory_iterator(); ++it) {
        std::error_code status_ec;
        if (it->is_directory(status_ec)) {
            std::error_code same_ec;
            if (fs::equivalent(it->path(), output_root, same_ec)) {
                it.disable_recursion_pending();
            }
            else if (ProjectFolder::detect(it->path())) {
                add_folder(it->path());
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(status_ec)) {
            continue;
        }

        const std::string extension = to_lower_ascii(it->path().extension().string());
        if (extension != ".ysm" && extension != ".mxc") {
            continue;
        }

        std::error_code size_ec;
        const uintmax_t size_bytes = it->file_size(size_ec);

        fs::path output_name = it->path().stem();
        if (extension == ".mxc" && to_lower_ascii(output_name.extension().string()) == ".ysm") {
            output_name = output_name.stem();
        }

        tasks.push_back(FileTask{
            it->path(),
            output_for(output_name),
            make_relative_utf8(it->path(), input_root),
            size_bytes,
            !size_ec,
            false
        });
    }

    std::sort(tasks.begin(), tasks.end(), [](const FileTask& lhs, const FileTask& rhs) {
        return PathUtils::path_to_utf8(lhs.input_file) < PathUtils::path_to_utf8(rhs.input_file);
    });

    return tasks;
}

bool has_duplicate_output_directories(const std::vector<FileTask>& tasks) {
    std::unordered_set<std::string> seen;
    seen.reserve(tasks.size());

    for (const auto& task : tasks) {
        const std::string output_key = PathUtils::path_to_utf8(task.target_output);
        if (!seen.insert(output_key).second) {
            return true;
        }
    }

    return false;
}

unsigned int resolve_worker_count(unsigned int requested_threads, std::size_t task_count) {
    if (task_count == 0) {
        return 1;
    }

#if YSM_WASM_TARGET
    (void)requested_threads;
    return 1;
#else
    unsigned int worker_count = requested_threads;
    if (worker_count == 0) {
        worker_count = std::thread::hardware_concurrency();
        if (worker_count == 0) {
            worker_count = 1;
        }
    }

    return std::max(1u, std::min(worker_count, static_cast<unsigned int>(task_count)));
#endif
}

std::string format_clock(double seconds) {
    const auto total = static_cast<unsigned long long>(seconds);
    std::ostringstream oss;
    oss << (total / 60) << ':' << std::setw(2) << std::setfill('0') << (total % 60);
    return oss.str();
}

ExportStats collect_output(const fs::path& directory) {
    ExportStats stats;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code status_ec;
        if (!it->is_regular_file(status_ec)) {
            continue;
        }
        ++stats.total;
        const fs::path relative = it->path().lexically_relative(directory);
        if (relative.has_parent_path()) {
            ++stats.groups[PathUtils::path_to_utf8(*relative.begin())];
        }
    }
    return stats;
}

std::vector<std::pair<std::string, std::size_t>> ordered_groups(const ExportStats& stats) {
    static constexpr const char* kPreferred[] = { "models", "animations", "textures", "sounds", "controller" };

    std::vector<std::pair<std::string, std::size_t>> result;
    for (const char* name : kPreferred) {
        if (const auto it = stats.groups.find(name); it != stats.groups.end()) {
            result.emplace_back(it->first, it->second);
        }
    }
    for (const auto& [name, count] : stats.groups) {
        if (std::find(std::begin(kPreferred), std::end(kPreferred), name) == std::end(kPreferred)) {
            result.emplace_back(name, count);
        }
    }
    return result;
}

std::string describe_output(const ExportStats& stats) {
    if (stats.total == 0) {
        return {};
    }

    std::string text = std::to_string(stats.total) + (stats.total == 1 ? " file" : " files");
    const char* separator = ": ";
    for (const auto& [name, count] : ordered_groups(stats)) {
        text += separator + name + " " + std::to_string(count);
        separator = ", ";
    }
    return text;
}

class ScopedStdoutSilencer {
public:
    explicit ScopedStdoutSilencer(bool enabled)
        : enabled_(enabled) {
#if YSM_WASM_TARGET
        enabled_ = false;
        return;
#endif
        if (!enabled_) {
            return;
        }

        null_stream_.open(PlatformCompat::null_device_path());
        previous_cout_buffer_ = std::cout.rdbuf(null_stream_.rdbuf());

        duplicated_stdout_fd_ = PlatformCompat::dup_fd(PlatformCompat::fileno_of(stdout));
        if (duplicated_stdout_fd_ == -1) {
            std::cout.rdbuf(previous_cout_buffer_);
            throw std::runtime_error("Failed to duplicate stdout handle.");
        }

        std::fflush(stdout);

#ifdef _WIN32
        FILE* redirected_stdout = nullptr;
        if (freopen_s(&redirected_stdout, PlatformCompat::null_device_path(), "w", stdout) != 0) {
            PlatformCompat::close_fd(duplicated_stdout_fd_);
            duplicated_stdout_fd_ = -1;
            std::cout.rdbuf(previous_cout_buffer_);
            throw std::runtime_error("Failed to redirect stdout to the null device.");
        }
#else
        if (std::freopen(PlatformCompat::null_device_path(), "w", stdout) == nullptr) {
            PlatformCompat::close_fd(duplicated_stdout_fd_);
            duplicated_stdout_fd_ = -1;
            std::cout.rdbuf(previous_cout_buffer_);
            throw std::runtime_error("Failed to redirect stdout to the null device.");
        }
#endif
    }

    ScopedStdoutSilencer(const ScopedStdoutSilencer&) = delete;
    ScopedStdoutSilencer& operator=(const ScopedStdoutSilencer&) = delete;

    ~ScopedStdoutSilencer() {
        release();
    }

    void release() {
        if (!enabled_) {
            return;
        }
        enabled_ = false;

        std::fflush(stdout);
        if (duplicated_stdout_fd_ != -1) {
            PlatformCompat::dup2_fd(duplicated_stdout_fd_, PlatformCompat::fileno_of(stdout));
            PlatformCompat::close_fd(duplicated_stdout_fd_);
        }
        std::clearerr(stdout);

        if (previous_cout_buffer_ != nullptr) {
            std::cout.rdbuf(previous_cout_buffer_);
        }
    }

private:
    bool enabled_ = false;
    std::ofstream null_stream_;
    std::streambuf* previous_cout_buffer_ = nullptr;
    int duplicated_stdout_fd_ = -1;
};

class Terminal {
public:
    explicit Terminal(FILE* stream)
        : stream_(stream), interactive_(PlatformCompat::is_interactive(stream)) {
        if (!interactive_) {
            return;
        }
        vt_ = PlatformCompat::enable_virtual_terminal(stream);
        if (PlatformCompat::has_environment("NO_COLOR")) {
            return;
        }
        ansi_ = vt_;
        if (!ansi_) {
            default_attributes_ = PlatformCompat::console_attributes(stream);
        }
    }

    bool interactive() const { return interactive_; }

    std::size_t columns() const {
        const int columns = PlatformCompat::console_columns(stream_);
        return columns >= 20 ? static_cast<std::size_t>(columns) : kFallbackColumns;
    }

    std::size_t rows() const {
        const int rows = PlatformCompat::console_rows(stream_);
        return rows > 0 ? static_cast<std::size_t>(rows) : kFallbackRows;
    }

    void write(std::string_view text) {
        if (framing_) {
            frame_ += text;
            return;
        }
        PlatformCompat::write_text(stream_, text);
    }

    void begin_frame() {
        framing_ = default_attributes_ < 0;
    }

    void end_frame() {
        flush_frame();
        framing_ = false;
    }

    void write(const Line& line, std::string_view prefix, std::string_view suffix) {
        if (default_attributes_ >= 0) {
            write(prefix);
            for (const Span& span : line) {
                if (span.text.empty()) {
                    continue;
                }
                if (span.column != 0) {
                    PlatformCompat::move_cursor_column(stream_, static_cast<int>(span.column));
                }
                const int attributes = legacy_attributes(span.tone);
                if (attributes == default_attributes_) {
                    write(span.text);
                    continue;
                }
                PlatformCompat::set_console_attributes(stream_, attributes);
                write(span.text);
                PlatformCompat::set_console_attributes(stream_, default_attributes_);
            }
            write(suffix);
            return;
        }

        std::string buffer(prefix);
        for (const Span& span : line) {
            if (span.text.empty()) {
                continue;
            }
            if (span.column != 0 && interactive_) {
                if (vt_) {
                    buffer += "\x1b[" + std::to_string(span.column + 1) + "G";
                }
                else {
                    write(buffer);
                    buffer.clear();
                    flush_frame();
                    PlatformCompat::move_cursor_column(stream_, static_cast<int>(span.column));
                }
            }
            if (ansi_ && span.tone != Tone::Plain) {
                buffer += ansi_code(span.tone);
                buffer += span.text;
                buffer += "\x1b[0m";
            }
            else {
                buffer += span.text;
            }
        }
        buffer += suffix;
        write(buffer);
    }

    void print(const Line& line) {
        write(line, "", "\n");
    }

    bool can_move_cursor() const {
        return interactive_ && PlatformCompat::supports_cursor_motion(stream_);
    }

    void move_up(int lines) {
        if (vt_) {
            write("\x1b[" + std::to_string(lines) + "A\r");
            return;
        }
        flush_frame();
        PlatformCompat::move_cursor_up(stream_, lines);
    }

    bool can_clear() const {
        return vt_;
    }

    void clear_below() {
        write("\x1b[J");
    }

    void flush() {
        std::fflush(stream_);
    }

private:
    void flush_frame() {
        if (frame_.empty()) {
            return;
        }
        PlatformCompat::write_text(stream_, frame_);
        frame_.clear();
    }

    static const char* ansi_code(Tone tone) {
        switch (tone) {
        case Tone::Dim: return "\x1b[90m";
        case Tone::Accent: return "\x1b[36m";
        case Tone::Strong: return "\x1b[1m";
        case Tone::Good: return "\x1b[32m";
        case Tone::Warn: return "\x1b[33m";
        case Tone::Bad: return "\x1b[91m";
        default: return "";
        }
    }

    int legacy_attributes(Tone tone) const {
        const int base = default_attributes_ & ~0x0F;
        const bool light_background = (default_attributes_ & 0x80) != 0;
        const int bright = light_background ? 0 : 8;
        switch (tone) {
        case Tone::Dim: return base | (light_background ? 0 : 8);
        case Tone::Accent: return base | 3 | bright;
        case Tone::Strong: return light_background ? (default_attributes_ & ~0x08) : (default_attributes_ | 0x08);
        case Tone::Good: return base | 2 | bright;
        case Tone::Warn: return base | 6 | bright;
        case Tone::Bad: return base | 4 | bright;
        default: return default_attributes_;
        }
    }

    FILE* stream_;
    bool interactive_ = false;
    bool vt_ = false;
    bool ansi_ = false;
    bool framing_ = false;
    std::string frame_;
    int default_attributes_ = -1;
};

struct BatchSummary {
    std::size_t completed = 0;
    std::size_t failed = 0;
    std::size_t warned_files = 0;
    std::size_t warnings = 0;
    uintmax_t bytes = 0;
    ExportStats exported;
    std::vector<std::pair<std::string, std::string>> failures;
    std::vector<std::string> unfinished;
    std::size_t emitted = 0;
};

class BatchView {
public:
    BatchView(Terminal& terminal, std::size_t total, std::size_t worker_count, std::size_t name_columns, bool list_all, bool trace)
        : terminal_(terminal),
          total_(total),
          slots_(worker_count),
          name_columns_(name_columns),
          list_all_(list_all),
          trace_(trace),
          live_(terminal.interactive() && YSM_WASM_TARGET == 0),
          stacked_(live_ && terminal.can_move_cursor()),
          started_at_(std::chrono::steady_clock::now()) {
    }

    BatchView(const BatchView&) = delete;
    BatchView& operator=(const BatchView&) = delete;

    ~BatchView() {
        stop();
    }

    void start() {
#if !YSM_WASM_TARGET
        if (!live_ || ticker_.joinable()) {
            return;
        }
        stop_requested_ = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ticking_ = true;
        }
        ticker_ = std::thread([this]() {
            while (!stop_requested_) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    flush_locked(true);
                }
                std::this_thread::sleep_for(kRefreshInterval);
            }
        });
#endif
    }

    void stop() {
#if !YSM_WASM_TARGET
        stop_requested_ = true;
        if (ticker_.joinable()) {
            ticker_.join();
        }
#endif
        std::lock_guard<std::mutex> lock(mutex_);
        ticking_ = false;
        flush_locked(false);
    }

    void note(const std::string& text) {
        std::lock_guard<std::mutex> lock(mutex_);
        emit_locked({ Line{ { Tone::Accent, "  note  " }, { Tone::Plain, text } } });
    }

    void begin(std::size_t worker, std::size_t index, const std::string& name) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (worker < slots_.size()) {
            slots_[worker] = Slot{ true, name, std::chrono::steady_clock::now() };
        }
        if (trace_) {
            emit_locked({ Line{
                { Tone::Accent, "  run   " },
                { Tone::Dim, "[" + std::to_string(index + 1) + "/" + std::to_string(total_) + "] " },
                { Tone::Plain, clean(name) }
            } });
        }
    }

    bool live() const {
        return live_;
    }

    void trace(std::string_view text) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!text.empty() && text.back() == '\r') {
            text.remove_suffix(1);
        }
        emit_locked({ Line{ { Tone::Plain, clean(std::string(text)) } } });
    }

    BatchSummary summary() {
        std::lock_guard<std::mutex> lock(mutex_);
        return summary_locked();
    }

    BatchSummary interrupt() {
        std::lock_guard<std::mutex> lock(mutex_);
        ticking_ = false;
        flush_locked(false);
        closed_ = true;
        return summary_locked();
    }

    void finish(std::size_t worker, const FileReport& report) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++completed_;
        bytes_ += report.size_bytes;
        exported_.add(report.exported);
        warnings_ += report.warnings.size();
        if (!report.warnings.empty()) {
            ++warned_files_;
        }
        if (!report.success) {
            failures_.emplace_back(report.name, report.error_message);
        }
        if (worker < slots_.size()) {
            slots_[worker].busy = false;
        }

        std::vector<Line> lines;
        if (!report.success) {
            ++failed_;
            lines.push_back(row(report, Tone::Bad, "FAIL"));
            lines.push_back(detail(report.error_message));
            append_warnings(lines, report);
        }
        else if (!report.warnings.empty()) {
            ++warned_;
            lines.push_back(row(report, Tone::Warn, "warn"));
            append_warnings(lines, report);
        }
        else if (list_all_) {
            lines.push_back(row(report, Tone::Good, "ok"));
        }
        if (list_all_) {
            append_details(lines, report);
        }

        if (!live_ && !list_all_ && total_ >= 10) {
            const std::size_t step = completed_ * 10 / total_;
            if (step > last_step_) {
                last_step_ = step;
                const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_at_).count();
                lines.push_back(Line{ { Tone::Dim, "  ....  " + std::to_string(completed_) + "/" + std::to_string(total_)
                    + "  " + std::to_string(completed_ * 100 / total_) + "%"
                    + "  " + format_file_rate(completed_, elapsed) + "  " + format_byte_rate(bytes_, elapsed) } });
            }
        }

        emit_locked(lines);
    }

private:
    struct Slot {
        bool busy = false;
        std::string name;
        std::chrono::steady_clock::time_point started_at;
    };

    struct RegionLine {
        Line line;
        std::size_t used = 0;
        bool uncertain = false;
    };

    Line row(const FileReport& report, Tone tone, const char* label) const {
        const std::size_t columns = terminal_.columns();
        const std::size_t available = columns > kRowFixedColumns + kMinNameColumns ? columns - kRowFixedColumns : kMinNameColumns;
        const std::size_t name_columns = std::min(name_columns_, available);
        return Line{
            { Tone::Plain, "  " },
            { tone, pad_right(label, 4) },
            { Tone::Plain, "  " + pad_right(fit(clean(report.name), name_columns), name_columns) },
            { Tone::Dim, "  " + pad_right(report.kind.empty() ? "-" : report.kind, 3)
                + "  " + pad_left(report.size_text, 8)
                + "  " + pad_left(format_seconds(report.elapsed_seconds), 7), 8 + name_columns }
        };
    }

    static Line detail(const std::string& message) {
        return Line{ { Tone::Plain, std::string(kDetailIndent, ' ') + clean(message) } };
    }

    Line info(const std::string& text) const {
        const std::string cleaned = clean(text);
        const std::size_t columns = terminal_.columns();
        const bool clip = terminal_.interactive() && columns > kDetailIndent + kMinNameColumns;
        return Line{ { Tone::Dim, std::string(kDetailIndent, ' ') + (clip ? fit(cleaned, columns - 1 - kDetailIndent) : cleaned) } };
    }

    void append_details(std::vector<Line>& lines, const FileReport& report) const {
        std::string stages = "parse " + format_seconds(report.parse_seconds);
        if (report.success) {
            stages += " | export " + format_seconds(report.export_seconds);
        }
        for (const std::string& note : report.notes) {
            stages += " | " + note;
        }
        lines.push_back(info(stages));
        if (report.exported.total != 0) {
            lines.push_back(info(describe_output(report.exported)));
        }
    }

    static void append_warnings(std::vector<Line>& lines, const FileReport& report) {
        const std::size_t shown = std::min(report.warnings.size(), kMaxWarningsPerFile);
        for (std::size_t index = 0; index < shown; ++index) {
            lines.push_back(detail(report.warnings[index]));
        }
        if (shown < report.warnings.size()) {
            lines.push_back(detail("... " + std::to_string(report.warnings.size() - shown) + " more warning(s)"));
        }
    }

    BatchSummary summary_locked() const {
        BatchSummary result;
        result.completed = completed_;
        result.failed = failed_;
        result.warned_files = warned_files_;
        result.warnings = warnings_;
        result.bytes = bytes_;
        result.exported = exported_;
        result.failures = failures_;
        result.emitted = emitted_;
        for (const Slot& slot : slots_) {
            if (slot.busy) {
                result.unfinished.push_back(slot.name);
            }
        }
        return result;
    }

    void emit_locked(const std::vector<Line>& lines) {
        if (lines.empty() || closed_) {
            return;
        }
        emitted_ += lines.size();
        pending_.insert(pending_.end(), lines.begin(), lines.end());
        if (ticking_) {
            return;
        }
        if (trace_) {
            std::cout.flush();
            std::fflush(stdout);
        }
        flush_locked(false);
    }

    void flush_locked(bool redraw) {
        if (closed_) {
            return;
        }
        terminal_.begin_frame();
        if (!pending_.empty() || !redraw) {
            erase_locked();
            for (const Line& line : pending_) {
                terminal_.print(line);
            }
            pending_.clear();
        }
        if (redraw) {
            draw_locked();
        }
        terminal_.end_frame();
    }

    void erase_locked() {
        if (drawn_rows_ == 0) {
            return;
        }
        const std::size_t rows = drawn_rows_;
        drawn_rows_ = 0;
        if (terminal_.can_clear()) {
            if (rows > 1) {
                terminal_.move_up(static_cast<int>(rows - 1));
            }
            else {
                terminal_.write("\r");
            }
            terminal_.clear_below();
            return;
        }
        const std::size_t columns = std::min(drawn_columns_, terminal_.columns());
        const std::string blank = "\r" + std::string(columns - 1, ' ') + "\r";
        terminal_.write(blank);
        for (std::size_t row = 1; row < rows; ++row) {
            terminal_.move_up(1);
            terminal_.write(blank);
        }
    }

    RegionLine totals_line(std::size_t limit) const {
        RegionLine entry;
        entry.line = Line{
            { Tone::Plain, "  " },
            { Tone::Strong, std::to_string(completed_) },
            { Tone::Dim, completed_ == 1 ? " file parsed" : " files parsed" }
        };
        for (const Span& span : entry.line) {
            entry.used += span.text.size();
        }
        for (const auto& [name, count] : ordered_groups(exported_)) {
            const std::string value = std::to_string(count);
            const std::size_t width = 3 + value.size() + 1 + name.size();
            if (entry.used + width > limit) {
                break;
            }
            entry.line.push_back({ Tone::Dim, " | " });
            entry.line.push_back({ Tone::Strong, value });
            entry.line.push_back({ Tone::Dim, " " + name });
            entry.used += width;
        }
        return entry;
    }

    RegionLine progress_line(std::size_t columns, std::size_t limit, double elapsed, bool with_name) const {
        const std::size_t safe_total = total_ == 0 ? 1 : total_;
        const std::size_t bar_width = columns >= 72 ? 24 : (columns >= 60 ? 10 : 0);
        const std::size_t filled = completed_ * bar_width / safe_total;

        RegionLine entry;
        Line& line = entry.line;
        line.push_back({ Tone::Plain, "  " });
        if (bar_width != 0) {
            line.push_back({ Tone::Plain, "[" });
            line.push_back({ Tone::Good, std::string(filled, '#') });
            line.push_back({ Tone::Dim, std::string(bar_width - filled, '.') });
            line.push_back({ Tone::Plain, "] " });
        }
        line.push_back({ Tone::Strong, pad_left(std::to_string(completed_ * 100 / safe_total) + "%", 4) });
        line.push_back({ Tone::Plain, "  " + std::to_string(completed_) + "/" + std::to_string(total_) });
        line.push_back({ Tone::Dim, "  " + format_clock(elapsed) });

        Line alerts;
        if (failed_ != 0) {
            alerts.push_back({ Tone::Bad, "  " + std::to_string(failed_) + " failed" });
        }
        if (warned_ != 0) {
            alerts.push_back({ Tone::Warn, "  " + std::to_string(warned_) + " warn" });
        }

        std::size_t reserved = 0;
        for (const Span& span : line) {
            reserved += span.text.size();
        }
        for (const Span& span : alerts) {
            reserved += span.text.size();
        }
        if (completed_ != 0 && elapsed > 0.0) {
            for (const std::string& rate : { format_file_rate(completed_, elapsed), format_byte_rate(bytes_, elapsed) }) {
                if (reserved + 2 + rate.size() > limit) {
                    break;
                }
                line.push_back({ Tone::Accent, "  " + rate });
                reserved += 2 + rate.size();
            }
        }
        line.insert(line.end(), alerts.begin(), alerts.end());

        for (Span& span : line) {
            if (entry.used + span.text.size() > limit) {
                span.text.resize(limit - entry.used);
            }
            entry.used += span.text.size();
        }

        if (!with_name || limit < entry.used + 2 + kMinNameColumns) {
            return entry;
        }
        const Slot* latest = nullptr;
        for (const Slot& slot : slots_) {
            if (slot.busy && (latest == nullptr || slot.started_at > latest->started_at)) {
                latest = &slot;
            }
        }
        if (latest != nullptr) {
            const std::string name = fit(clean(latest->name), limit - entry.used - 2);
            const TextWidth width = measure(name);
            entry.uncertain = width.uncertain;
            entry.used += 2 + width.columns;
            line.push_back({ Tone::Dim, "  " + name });
        }
        return entry;
    }

    void append_thread_lines(std::vector<RegionLine>& region, std::size_t limit, std::chrono::steady_clock::time_point now) const {
        const std::size_t workers = slots_.size();
        if (workers == 0 || limit < kMinCellColumns) {
            return;
        }

        const std::size_t max_rows = std::clamp<std::size_t>(terminal_.rows() / 3, 1, kMaxThreadRows);
        const std::size_t max_cells = std::max<std::size_t>(1, limit / kMinCellColumns);
        std::size_t cells = std::clamp<std::size_t>(limit / kPreferredCellColumns, 1, std::min(workers, max_cells));
        while (cells < max_cells && cells < workers && (workers + cells - 1) / cells > max_rows) {
            ++cells;
        }
        const std::size_t rows = std::min(max_rows, (workers + cells - 1) / cells);
        const std::size_t cell_columns = limit / cells;
        const std::size_t visible = std::min(workers, rows * cells);
        const std::size_t hidden = workers - visible;
        const std::size_t digits = std::to_string(workers).size();

        std::vector<std::size_t> order(workers);
        std::iota(order.begin(), order.end(), std::size_t{ 0 });
        if (hidden != 0) {
            std::stable_partition(order.begin(), order.end(), [this](std::size_t slot) { return slots_[slot].busy; });
        }

        for (std::size_t row = 0; row < rows; ++row) {
            RegionLine entry;
            for (std::size_t cell = 0; cell < cells; ++cell) {
                const std::size_t index = cell * rows + row;
                if (index >= visible) {
                    break;
                }
                entry.used += cell_columns;
                if (hidden != 0 && index + 1 == visible) {
                    entry.line.push_back({ Tone::Dim, pad_right(fit("  +" + std::to_string(hidden + 1) + " more", cell_columns), cell_columns), cell * cell_columns });
                    continue;
                }

                const Slot& slot = slots_[order[index]];
                const std::string label = "  #" + pad_left(std::to_string(order[index] + 1), digits) + " ";
                if (!slot.busy) {
                    entry.line.push_back({ Tone::Dim, pad_right(label + "idle", cell_columns), cell * cell_columns });
                    continue;
                }

                const std::string clock = format_clock(std::chrono::duration<double>(now - slot.started_at).count()) + " ";
                const std::size_t name_columns = cell_columns - label.size() - clock.size();
                const std::string name = fit(clean(slot.name), name_columns);
                entry.uncertain = entry.uncertain || measure(name).uncertain;
                entry.line.push_back({ Tone::Dim, label + clock, cell * cell_columns });
                entry.line.push_back({ Tone::Plain, pad_right(name, name_columns) });
            }
            region.push_back(std::move(entry));
        }
    }

    void draw_locked() {
        const std::size_t columns = terminal_.columns();
        const std::size_t limit = columns - 1;
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - started_at_).count();

        std::vector<RegionLine> region;
        if (stacked_) {
            region.push_back(totals_line(limit));
        }
        region.push_back(progress_line(columns, limit, elapsed, !stacked_));
        if (stacked_) {
            append_thread_lines(region, limit, now);
        }

        std::string signature = std::to_string(columns);
        for (const RegionLine& entry : region) {
            signature += '\n';
            for (const Span& span : entry.line) {
                signature += span.text;
            }
        }
        if (drawn_rows_ != 0 && signature == drawn_signature_) {
            return;
        }

        if (drawn_rows_ != 0 && (drawn_rows_ != region.size() || drawn_columns_ != columns)) {
            erase_locked();
        }
        if (drawn_rows_ > 1) {
            terminal_.move_up(static_cast<int>(drawn_rows_ - 1));
        }

        for (std::size_t index = 0; index < region.size(); ++index) {
            const RegionLine& entry = region[index];
            std::string prefix = "\r";
            std::string suffix;
            if (terminal_.can_clear()) {
                prefix += kEraseLine;
            }
            else {
                if (entry.uncertain) {
                    prefix += std::string(limit, ' ') + "\r";
                }
                if (entry.used < limit) {
                    suffix.assign(limit - entry.used, ' ');
                }
            }
            if (index + 1 != region.size()) {
                suffix += "\r\n";
            }
            terminal_.write(entry.line, prefix, suffix);
        }

        drawn_rows_ = region.size();
        drawn_columns_ = columns;
        drawn_signature_ = std::move(signature);
    }

    Terminal& terminal_;
    std::size_t total_ = 0;
    std::size_t name_columns_ = kMinNameColumns;
    bool list_all_ = false;
    bool trace_ = false;
    bool live_ = false;
    bool stacked_ = false;
    ExportStats exported_;
    std::chrono::steady_clock::time_point started_at_;
    std::atomic<bool> stop_requested_ = false;
    std::thread ticker_;
    std::mutex mutex_;
    std::vector<Slot> slots_;
    std::size_t completed_ = 0;
    uintmax_t bytes_ = 0;
    std::size_t failed_ = 0;
    std::size_t warned_ = 0;
    std::size_t last_step_ = 0;
    std::size_t emitted_ = 0;
    std::size_t drawn_rows_ = 0;
    bool ticking_ = false;
    bool closed_ = false;
    std::size_t warned_files_ = 0;
    std::size_t warnings_ = 0;
    std::vector<std::pair<std::string, std::string>> failures_;
    std::size_t drawn_columns_ = kFallbackColumns;
    std::string drawn_signature_;
    std::vector<Line> pending_;
};

Line field(const std::string& label, const std::string& value, Tone tone = Tone::Plain) {
    return Line{ { Tone::Dim, "  " + pad_right(label, 10) }, { tone, value } };
}

bool is_break_glyph(char32_t code) {
    return code == ' ' || code == ',' || code == '|' || code == '/' || code == '\\';
}

std::vector<std::string> wrap_text(std::string_view text, std::size_t width) {
    std::vector<std::string> lines;
    std::size_t line_start = 0;
    std::size_t columns = 0;
    std::size_t break_at = std::string_view::npos;
    std::size_t offset = 0;
    while (offset < text.size()) {
        const Glyph glyph = next_glyph(text, offset);
        const std::size_t glyph_columns = glyph_width(glyph.code).columns;
        if (columns + glyph_columns > width && offset > line_start) {
            const std::size_t cut = break_at != std::string_view::npos && break_at > line_start ? break_at : offset;
            std::string_view piece = text.substr(line_start, cut - line_start);
            while (!piece.empty() && piece.back() == ' ') {
                piece.remove_suffix(1);
            }
            lines.emplace_back(piece);
            line_start = cut;
            while (line_start < text.size() && text[line_start] == ' ') {
                ++line_start;
            }
            offset = line_start;
            columns = 0;
            break_at = std::string_view::npos;
            continue;
        }
        columns += glyph_columns;
        offset += glyph.length;
        if (is_break_glyph(glyph.code)) {
            break_at = offset;
        }
    }
    if (line_start < text.size() || lines.empty()) {
        lines.emplace_back(text.substr(line_start));
    }
    return lines;
}

void print_wrapped(Terminal& terminal, std::size_t indent, const std::string& text, Tone tone = Tone::Plain) {
    const std::string padding(indent, ' ');
    const std::size_t columns = terminal.columns();
    if (!terminal.interactive() || columns <= indent + kMinNameColumns) {
        terminal.print(Line{ { Tone::Plain, padding }, { tone, text } });
        return;
    }
    for (const std::string& piece : wrap_text(text, columns - 1 - indent)) {
        terminal.print(Line{ { Tone::Plain, padding }, { tone, piece } });
    }
}

void print_field(Terminal& terminal, const std::string& label, const std::string& value, Tone tone = Tone::Plain) {
    constexpr std::size_t kValueColumn = 12;
    const std::size_t columns = terminal.columns();
    if (!terminal.interactive() || columns <= kValueColumn + kMinNameColumns) {
        terminal.print(field(label, value, tone));
        return;
    }
    const std::vector<std::string> pieces = wrap_text(value, columns - 1 - kValueColumn);
    terminal.print(field(label, pieces.front(), tone));
    for (std::size_t index = 1; index < pieces.size(); ++index) {
        terminal.print(Line{ { Tone::Plain, std::string(kValueColumn, ' ') }, { tone, pieces[index] } });
    }
}

} // namespace

int main(int argc, char** argv) {
    PlatformCompat::init_console_utf8();

    CLI::App app{ "YSM File Decryptor" };
    app.set_version_flag("--version", YSM_PARSER_VERSION, "Show version information and exit.");

    std::string input_dir_path;
    std::string base_output_dir;
    bool verbose = false;
    bool quiet = false;
    bool trace = false;
    bool debug = false;
    bool formatJson = false;
    std::string output_format = "blockbench";
    unsigned int requested_threads = 0;

    app.add_option("-i,--input", input_dir_path, "Path to the input directory.")
        ->required();
    app.add_option("-o,--output", base_output_dir, "Path to the base output directory.")
        ->required();
    app.add_flag("-v,--verbose", verbose, "List every file with its format, stage timings and exported files (default).");
    app.add_flag("-q,--quiet", quiet, "Only list files with warnings or failures.");
    app.add_flag("--trace", trace, "Print the raw parser trace (forces --threads 1).");
    app.add_flag("-d,--debug", debug, "Export all binary products (Only for V3).");
    app.add_flag("-f,--format", formatJson, "Format all json (Only for V3).");
    app.add_option("--output-format", output_format, "Convert every .ysm/.mxc file and model folder to: blockbench (project folder), v1, v2 or v3.")
        ->check(CLI::IsMember(std::vector<std::string>{ "blockbench", "v1", "v2", "v3" }));
    app.add_option("-j,--threads", requested_threads, "Number of files to process in parallel. 0 = auto.");

#if YSM_WASM_TARGET
    requested_threads = 1;
#endif

    CLI11_PARSE(app, argc, argv);
    verbose = verbose || !quiet;
    const OutputFormat output_target = OutputFormats::parse(output_format).value_or(OutputFormat::Blockbench);

    Terminal err(stderr);
    Terminal out(stdout);

    try {
        const fs::path input_root = PathUtils::utf8_to_path(input_dir_path);
        const fs::path output_root = PathUtils::utf8_to_path(base_output_dir);

        if (!fs::exists(input_root)) {
            throw std::runtime_error("Input directory does not exist: " + input_dir_path);
        }
        if (!fs::is_directory(input_root)) {
            throw std::runtime_error("Input path is not a directory: " + input_dir_path);
        }

        if (fs::exists(output_root) && !fs::is_directory(output_root)) {
            throw std::runtime_error("Output path is not a directory: " + base_output_dir);
        }
        if (!fs::exists(output_root)) {
            fs::create_directories(output_root);
        }

        err.print(Line{ { Tone::Strong, "YSMParser" }, { Tone::Dim, " " YSM_PARSER_VERSION } });
        err.write("\n");

        const std::vector<FileTask> tasks = collect_file_tasks(input_root, output_root, output_target);
        if (tasks.empty()) {
            err.print(Line{ { Tone::Plain, "  No .ysm/.mxc files or model folders found in " + PathUtils::path_to_utf8(input_root) } });
            return 0;
        }

        std::vector<std::string> notes;
        unsigned int worker_count = resolve_worker_count(requested_threads, tasks.size());
#if YSM_WASM_TARGET
        if (requested_threads > 1) {
            notes.emplace_back("WebAssembly target runs on a single thread.");
        }
#endif
        if (trace && worker_count > 1) {
            notes.emplace_back("--trace needs ordered output; using 1 thread.");
            worker_count = 1;
        }
        if (worker_count > 1 && has_duplicate_output_directories(tasks)) {
            notes.emplace_back("Duplicate output directory names; using 1 thread to avoid collisions.");
            worker_count = 1;
        }

        print_field(err, "Input", PathUtils::path_to_utf8(input_root));
        print_field(err, "Output", PathUtils::path_to_utf8(output_root));
        print_field(err, "Format", std::string(OutputFormats::name(output_target)));
        print_field(err, "Files", std::to_string(tasks.size()) + "  (" + std::to_string(worker_count)
            + (worker_count == 1 ? " thread)" : " threads)"));
        err.write("\n");

        std::size_t name_columns = kMinNameColumns;
        for (const FileTask& task : tasks) {
            name_columns = std::max(name_columns, measure(task.relative_input).columns);
        }
        name_columns = std::min(name_columns, kMaxNameColumns);

        BatchView view(err, tasks.size(), worker_count, name_columns, verbose || trace, trace);
        for (const std::string& note : notes) {
            view.note(note);
        }

        const auto batch_start = std::chrono::steady_clock::now();
        std::vector<FileReport> reports(tasks.size());

        auto process_task = [&](std::size_t worker, std::size_t index) {
            const FileTask& task = tasks[index];
            FileReport& report = reports[index];
            report.name = task.relative_input;
            report.size_text = task.size_known ? format_size(task.size_bytes) : std::string("?");
            report.size_bytes = task.size_known ? task.size_bytes : 0;

            view.begin(worker, index, report.name);
            const auto file_start = std::chrono::steady_clock::now();

            auto stage_start = file_start;
            auto close_stage = [&](double& seconds) {
                const auto now = std::chrono::steady_clock::now();
                seconds = std::chrono::duration<double>(now - stage_start).count();
                stage_start = now;
            };

            std::string trace_partial;
            std::function<void(std::string_view)> trace_relay = [&](std::string_view text) {
                trace_partial.append(text);
                std::size_t start = 0;
                for (std::size_t end = trace_partial.find('\n'); end != std::string::npos; end = trace_partial.find('\n', start)) {
                    view.trace(std::string_view(trace_partial).substr(start, end - start));
                    start = end + 1;
                }
                trace_partial.erase(0, start);
            };
            if (trace && view.live()) {
                ParserLog::trace_sink = &trace_relay;
            }

            {
                ParserLog::Scope log_scope(report.warnings, report.notes);
                try {
                    if (output_target == OutputFormat::Blockbench) {
                        if (!fs::exists(task.target_output)) {
                            fs::create_directories(task.target_output);
                        }
                        if (task.is_folder) {
                            report.kind = "dir";
                            const ProjectFiles files = ProjectFolder::load(task.input_file);
                            close_stage(report.parse_seconds);
                            ProjectFolder::save(files, task.target_output);
                            close_stage(report.export_seconds);
                        }
                        else {
                            auto parser = YSMParserFactory::Create(PathUtils::path_to_utf8(task.input_file));
                            parser->setVerbose(trace);
                            parser->setDebug(debug);
                            parser->setFormatJson(formatJson);
                            report.kind = "v" + std::to_string(parser->getYSGPVersion());

                            parser->parse();
                            close_stage(report.parse_seconds);

                            parser->saveToDirectory(PathUtils::path_to_utf8(task.target_output));
                            close_stage(report.export_seconds);
                        }
                    }
                    else {
                        ProjectFiles files;
                        if (task.is_folder) {
                            report.kind = "dir";
                            files = ProjectFolder::load(task.input_file);
                        }
                        else {
                            auto parser = YSMParserFactory::Create(PathUtils::path_to_utf8(task.input_file));
                            parser->setVerbose(trace);
                            parser->setFormatJson(formatJson);
                            report.kind = "v" + std::to_string(parser->getYSGPVersion());
                            parser->parse();
                            files = parser->exportFiles();
                        }
                        close_stage(report.parse_seconds);

                        const std::vector<uint8_t> encoded = YSMWriterFactory::Create(output_target)->write(files);
                        std::error_code same_ec;
                        if (fs::equivalent(task.input_file, task.target_output, same_ec)) {
                            throw std::runtime_error("Output would overwrite the input file");
                        }
                        if (task.target_output.has_parent_path()) {
                            fs::create_directories(task.target_output.parent_path());
                        }
                        std::ofstream output(task.target_output, std::ios::out | std::ios::binary | std::ios::trunc);
                        if (!output.is_open()) {
                            throw std::runtime_error("Failed to write " + PathUtils::path_to_utf8(task.target_output));
                        }
                        output.write(reinterpret_cast<const char*>(encoded.data()), static_cast<std::streamsize>(encoded.size()));
                        output.close();
                        if (!output) {
                            throw std::runtime_error("Failed to write " + PathUtils::path_to_utf8(task.target_output));
                        }
                        close_stage(report.export_seconds);
                    }

                    report.success = true;
                }
                catch (const std::exception& e) {
                    report.error_message = e.what();
                }
                catch (...) {
                    report.error_message = "Caught an unknown or cross-boundary exception.";
                }
            }

            ParserLog::trace_sink = nullptr;
            if (!trace_partial.empty()) {
                view.trace(trace_partial);
            }

            if (!report.success) {
                close_stage(report.parse_seconds);
            }
            if (report.success) {
                if (output_target == OutputFormat::Blockbench) {
                    report.exported = collect_output(task.target_output);
                }
                else {
                    report.exported.total = 1;
                }
            }
            report.elapsed_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - file_start).count();
            view.finish(worker, report);
        };

        auto print_report = [&](const BatchSummary& summary, bool interrupted) {
            const double batch_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - batch_start).count();
            const std::size_t succeeded = summary.completed - summary.failed;

            err.flush();
            if (summary.emitted != 0) {
                out.write("\n");
            }
            print_field(out, "Total", std::to_string(tasks.size()));
            if (interrupted) {
                print_field(out, "Stopped", "interrupted after " + std::to_string(summary.completed) + " file(s), "
                    + std::to_string(summary.unfinished.size()) + " unfinished, "
                    + std::to_string(tasks.size() - summary.completed - summary.unfinished.size()) + " not started", Tone::Warn);
            }
            print_field(out, "Success", std::to_string(succeeded), succeeded != 0 ? Tone::Good : Tone::Plain);
            print_field(out, "Failed", std::to_string(summary.failed), summary.failed != 0 ? Tone::Bad : Tone::Plain);
            if (summary.warnings != 0) {
                print_field(out, "Warnings", std::to_string(summary.warnings) + " in " + std::to_string(summary.warned_files) + " file(s)", Tone::Warn);
            }
            if (summary.exported.total != 0) {
                print_field(out, "Exported", describe_output(summary.exported));
            }
            print_field(out, "Time", format_seconds(batch_seconds));
            if (summary.completed != 0) {
                print_field(out, "Speed", format_file_rate(summary.completed, batch_seconds) + ", " + format_byte_rate(summary.bytes, batch_seconds));
            }
            print_field(out, "Output", PathUtils::path_to_utf8(output_root));

            if (interrupted && !summary.unfinished.empty()) {
                out.write("\n");
                out.print(Line{ { Tone::Warn, "  Unfinished files" } });
                std::size_t listed = 0;
                for (const std::string& name : summary.unfinished) {
                    if (listed == kMaxListedFailures) {
                        out.print(Line{ { Tone::Dim, "    ... " + std::to_string(summary.unfinished.size() - listed) + " more" } });
                        break;
                    }
                    print_wrapped(out, 4, clean(name));
                    ++listed;
                }
            }

            if (summary.failed != 0 && summary.emitted > kSummaryListThreshold) {
                out.write("\n");
                out.print(Line{ { Tone::Bad, "  Failed files" } });
                std::size_t listed = 0;
                for (const auto& [name, message] : summary.failures) {
                    if (listed == kMaxListedFailures) {
                        out.print(Line{ { Tone::Dim, "    ... " + std::to_string(summary.failures.size() - listed) + " more" } });
                        break;
                    }
                    print_wrapped(out, 4, clean(name));
                    print_wrapped(out, 8, clean(message), Tone::Dim);
                    ++listed;
                }
            }
            out.flush();
        };

        {
            std::unique_ptr<ScopedStdoutSilencer> quiet_stdout;
            if (!trace || view.live()) {
                quiet_stdout = std::make_unique<ScopedStdoutSilencer>(true);
            }

            PlatformCompat::prefer_performance_cores();
            PlatformCompat::install_interrupt_handler();
            std::atomic<bool> batch_done{ false };
            std::thread watcher;
#if !YSM_WASM_TARGET
            watcher = std::thread([&]() {
                while (!batch_done.load()) {
                    if (PlatformCompat::interrupt_requested.load()) {
                        const BatchSummary summary = view.interrupt();
                        if (quiet_stdout) {
                            quiet_stdout->release();
                        }
                        print_report(summary, true);
                        std::fflush(stdout);
                        std::fflush(stderr);
                        std::_Exit(130);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                }
            });
#endif
            view.start();

            if (worker_count == 1) {
                for (std::size_t index = 0; index < tasks.size(); ++index) {
                    process_task(0, index);
                }
            }
            else {
                std::vector<std::size_t> schedule(tasks.size());
                std::iota(schedule.begin(), schedule.end(), std::size_t{ 0 });
                std::stable_sort(schedule.begin(), schedule.end(), [&](std::size_t left, std::size_t right) {
                    return tasks[left].size_bytes > tasks[right].size_bytes;
                });

                std::atomic<std::size_t> next_index{ 0 };
                std::vector<std::thread> workers;
                workers.reserve(worker_count);

                for (unsigned int worker = 0; worker < worker_count; ++worker) {
                    workers.emplace_back([&, worker]() {
                        while (true) {
                            const std::size_t position = next_index.fetch_add(1);
                            if (position >= schedule.size()) {
                                break;
                            }
                            process_task(worker, schedule[position]);
                        }
                    });
                }

                for (auto& worker : workers) {
                    worker.join();
                }
            }

            batch_done.store(true);
            if (watcher.joinable()) {
                watcher.join();
            }
            view.stop();
        }

        print_report(view.summary(), false);
    }
    catch (const std::exception& e) {
        err.print(Line{ { Tone::Bad, "error" }, { Tone::Plain, std::string(": ") + e.what() } });
        return 1;
    }

    return 0;
}
