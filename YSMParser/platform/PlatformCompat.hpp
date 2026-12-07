#pragma once

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <intrin.h>
#else
#include <csignal>
#if !defined(__EMSCRIPTEN__)
#include <unistd.h>
#include <sys/ioctl.h>
#endif
#endif

namespace PlatformCompat {

inline void init_console_utf8() {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
}

inline const char* null_device_path() {
#if defined(_WIN32)
    return "NUL";
#elif defined(__EMSCRIPTEN__)
    return "";
#else
    return "/dev/null";
#endif
}

inline int fileno_of(FILE* stream) {
#if defined(_WIN32)
    return _fileno(stream);
#elif defined(__EMSCRIPTEN__)
    (void)stream;
    return -1;
#else
    return ::fileno(stream);
#endif
}

inline int dup_fd(int fd) {
#if defined(_WIN32)
    return _dup(fd);
#elif defined(__EMSCRIPTEN__)
    (void)fd;
    return -1;
#else
    return ::dup(fd);
#endif
}

inline int dup2_fd(int old_fd, int new_fd) {
#if defined(_WIN32)
    return _dup2(old_fd, new_fd);
#elif defined(__EMSCRIPTEN__)
    (void)old_fd;
    (void)new_fd;
    return -1;
#else
    return ::dup2(old_fd, new_fd);
#endif
}

inline int close_fd(int fd) {
#if defined(_WIN32)
    return _close(fd);
#elif defined(__EMSCRIPTEN__)
    (void)fd;
    return 0;
#else
    return ::close(fd);
#endif
}

inline bool enable_virtual_terminal(FILE* stream) {
#if defined(_WIN32)
    const int fd = fileno_of(stream);
    if (fd < 0) {
        return false;
    }

    const intptr_t os_handle = _get_osfhandle(fd);
    if (os_handle == -1) {
        return false;
    }

    HANDLE handle = reinterpret_cast<HANDLE>(os_handle);
    DWORD mode = 0;
    if (!GetConsoleMode(handle, &mode)) {
        return false;
    }

    if ((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0) {
        return true;
    }

    return SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
#elif defined(__EMSCRIPTEN__)
    (void)stream;
    return false;
#else
    if (::isatty(fileno_of(stream)) == 0) {
        return false;
    }

    const char* term = std::getenv("TERM");
    return term != nullptr && std::strcmp(term, "dumb") != 0;
#endif
}

#if defined(_WIN32)
inline HANDLE console_handle(FILE* stream) {
    const int fd = fileno_of(stream);
    if (fd < 0) {
        return nullptr;
    }

    const intptr_t os_handle = _get_osfhandle(fd);
    if (os_handle == -1) {
        return nullptr;
    }

    HANDLE handle = reinterpret_cast<HANDLE>(os_handle);
    DWORD mode = 0;
    return GetConsoleMode(handle, &mode) != 0 ? handle : nullptr;
}
#endif

inline bool is_interactive(FILE* stream) {
#if defined(_WIN32)
    return console_handle(stream) != nullptr;
#elif defined(__EMSCRIPTEN__)
    (void)stream;
    return false;
#else
    return ::isatty(fileno_of(stream)) != 0;
#endif
}

inline int console_columns(FILE* stream) {
#if defined(_WIN32)
    HANDLE handle = console_handle(stream);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (handle == nullptr || !GetConsoleScreenBufferInfo(handle, &info)) {
        return 0;
    }

    const int window_columns = info.srWindow.Right - info.srWindow.Left + 1;
    const int buffer_columns = info.dwSize.X;
    return window_columns < buffer_columns ? window_columns : buffer_columns;
#elif defined(__EMSCRIPTEN__)
    (void)stream;
    return 0;
#else
    winsize size{};
    if (::ioctl(fileno_of(stream), TIOCGWINSZ, &size) != 0) {
        return 0;
    }
    return size.ws_col;
#endif
}

inline std::atomic<bool> interrupt_requested{ false };

#if defined(_WIN32)
inline BOOL WINAPI handle_console_control(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        interrupt_requested.store(true);
        return TRUE;
    }
    return FALSE;
}
#elif !defined(__EMSCRIPTEN__)
inline void handle_interrupt_signal(int) {
    interrupt_requested.store(true);
}
#endif

inline void install_interrupt_handler() {
#if defined(_WIN32)
    SetConsoleCtrlHandler(nullptr, FALSE);
    SetConsoleCtrlHandler(handle_console_control, TRUE);
#elif !defined(__EMSCRIPTEN__)
    std::signal(SIGINT, handle_interrupt_signal);
#endif
}

inline void prefer_performance_cores() {
#if defined(_WIN32) && defined(PROCESS_POWER_THROTTLING_CURRENT_VERSION)
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
#endif
}

inline int console_rows(FILE* stream) {
#if defined(_WIN32)
    HANDLE handle = console_handle(stream);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (handle == nullptr || !GetConsoleScreenBufferInfo(handle, &info)) {
        return 0;
    }

    return info.srWindow.Bottom - info.srWindow.Top + 1;
#elif defined(__EMSCRIPTEN__)
    (void)stream;
    return 0;
#else
    winsize size{};
    if (::ioctl(fileno_of(stream), TIOCGWINSZ, &size) != 0) {
        return 0;
    }
    return size.ws_row;
#endif
}

inline void write_text(FILE* stream, std::string_view text) {
    if (text.empty()) {
        return;
    }

#if defined(_WIN32)
    if (HANDLE handle = console_handle(stream); handle != nullptr) {
        std::fflush(stream);
        const int wide_length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
        if (wide_length > 0) {
            std::wstring wide(static_cast<std::size_t>(wide_length), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), wide_length);
            DWORD written = 0;
            WriteConsoleW(handle, wide.data(), static_cast<DWORD>(wide_length), &written, nullptr);
            return;
        }
    }
#endif
    std::fwrite(text.data(), 1, text.size(), stream);
}

inline bool supports_cursor_motion(FILE* stream) {
#if defined(_WIN32)
    return console_handle(stream) != nullptr;
#elif defined(__EMSCRIPTEN__)
    (void)stream;
    return false;
#else
    if (::isatty(fileno_of(stream)) == 0) {
        return false;
    }

    const char* term = std::getenv("TERM");
    return term != nullptr && std::strcmp(term, "dumb") != 0;
#endif
}

inline void move_cursor_up(FILE* stream, int lines) {
#if defined(_WIN32)
    HANDLE handle = console_handle(stream);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (handle == nullptr || !GetConsoleScreenBufferInfo(handle, &info)) {
        return;
    }

    std::fflush(stream);
    COORD position = info.dwCursorPosition;
    position.X = 0;
    position.Y = static_cast<SHORT>(position.Y > lines ? position.Y - lines : 0);
    SetConsoleCursorPosition(handle, position);
#elif defined(__EMSCRIPTEN__)
    (void)stream;
    (void)lines;
#else
    std::fprintf(stream, "\x1b[%dA\r", lines);
    std::fflush(stream);
#endif
}

inline void move_cursor_column(FILE* stream, int column) {
#if defined(_WIN32)
    HANDLE handle = console_handle(stream);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (handle == nullptr || !GetConsoleScreenBufferInfo(handle, &info)) {
        return;
    }

    std::fflush(stream);
    COORD position = info.dwCursorPosition;
    position.X = static_cast<SHORT>(column);
    SetConsoleCursorPosition(handle, position);
#else
    (void)stream;
    (void)column;
#endif
}

inline int console_attributes(FILE* stream) {
#if defined(_WIN32)
    HANDLE handle = console_handle(stream);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (handle == nullptr || !GetConsoleScreenBufferInfo(handle, &info)) {
        return -1;
    }
    return info.wAttributes;
#else
    (void)stream;
    return -1;
#endif
}

inline void set_console_attributes(FILE* stream, int attributes) {
#if defined(_WIN32)
    if (HANDLE handle = console_handle(stream); handle != nullptr && attributes >= 0) {
        std::fflush(stream);
        SetConsoleTextAttribute(handle, static_cast<WORD>(attributes));
    }
#else
    (void)stream;
    (void)attributes;
#endif
}

inline bool has_environment(const char* name) {
#if defined(_WIN32)
    char buffer[2];
    const DWORD length = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return length != 0;
#else
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0';
#endif
}

inline void debug_trap() {
#if defined(_MSC_VER)
    __debugbreak();
#elif defined(__clang__) || defined(__GNUC__)
    __builtin_trap();
#else
    std::raise(SIGTRAP);
#endif
}

} // namespace PlatformCompat

#ifndef _MSC_VER
#define __debugbreak() ::PlatformCompat::debug_trap()
#endif
