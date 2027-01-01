// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "log.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "common/crash.h"
#include "common/env.h"
#include "common/line_ring.h"

#if defined(__ANDROID__)
#include <android/log.h>
#endif

namespace openrac::log {
namespace {

namespace fs = std::filesystem;

// Returns the level OPENRAC_LOG names: debug or verbose, and Info for any other value or none.
Level initial_level() {
    const std::optional<std::string_view> named = env::value(env::Var::Log);

    // Each of the two levels below Info is named by its whole word, nothing else.
    if (named == "debug") {
        return Level::Debug;
    }

    // Verbose, the level between Debug and Info.
    if (named == "verbose") {
        return Level::Verbose;
    }

    return Level::Info;
}

// Returns the level the log keeps, read from OPENRAC_LOG at the first call. Read there rather than
// at static initialisation, so that env's one reading of the environment is not taken before main.
Level& current_level() {
    static Level level = initial_level();
    return level;
}

std::string find_home() {
#if defined(_WIN32)
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    std::string h = home != nullptr ? home : "";
    while (h.size() > 1 && (h.back() == '/' || h.back() == '\\')) {
        h.pop_back();
    }
    // A home of "/" (a service account) would turn every path into ~: none then.
    return h.size() > 1 ? h : std::string();
}

std::mutex g_lock;
std::FILE* g_file = nullptr;
int g_fd = -1;
std::size_t g_written = 0;
bool g_limit_told = false;

// The last lines, for a crash report (200 lines of up to 300 bytes: 60 KB, kept from the start).
LineRing<200, 300> g_recent;

// The header, kept in a buffer of its own so the crash handler reads it without allocating.
std::string g_header;
char g_header_copy[8192];
std::size_t g_header_length = 0;

const char* prefix(Level level) {
    switch (level) {
        case Level::Debug:
            return "debug";
        case Level::Verbose:
            return "verbose";
        case Level::Info:
            return "info";
        case Level::Warn:
            return "warning";
        case Level::Error:
            return "error";
    }
    return "?";
}

// A line to the terminal.
void write_terminal(std::string_view line) {
    std::fprintf(stderr, "%.*s\n", static_cast<int>(line.size()), line.data());
}

// A line to the session's file, flushed: a stop right after still has it.
void write_file(std::string_view line) {
    std::fwrite(line.data(), 1, line.size(), g_file);
    std::fputc('\n', g_file);
    std::fflush(g_file);
}

#if defined(__lv2ppu__)
// On the console a line's write now and then stands still: a tenth of a second, up to half a
// second (timed on the docks: 7 of a run's 24 stalls over 45 ms were a line's write, on the
// game's thread and on the render thread). There the lines go to a thread of their own, in
// their order, and the thread that logs only queues them. The last lines before a fault are in
// the crash report whether they reached the file or not (recent_lines). The thread ends at the
// program's exit, which on the console does not come about with a thread still there: a line
// logged after that is written by the thread that logs it.
class Writer {
public:
    Writer() : m_thread([this] { run(); }) {}

    // `line` to the terminal, or to the session's file as it is when the line's turn comes.
    // False once the thread has been told to end: the line is the caller's to write.
    bool put(std::string_view line, bool to_file) {
        {
            const std::scoped_lock hold(m_lock);
            if (m_ending) {
                return false;
            }
            if (m_lines.size() >= kMostWaiting) {
                ++m_lost;
                return true;
            }
            m_lines.push_back({std::string(line), to_file});
        }
        m_more.notify_one();
        return true;
    }

    // Returns when every line put so far is written.
    void drain() {
        std::unique_lock hold(m_lock);
        m_written.wait(hold, [this] { return m_lines.empty() && !m_writing; });
    }

    // Writes the lines put so far and ends the thread.
    void end() {
        {
            const std::scoped_lock hold(m_lock);
            m_ending = true;
        }
        m_more.notify_one();
        m_thread.join();
    }

private:
    struct Line {
        std::string text;
        bool to_file = false;
    };

    // Lines waiting while a write stands still; a second of the most the game logs is a few
    // dozen.
    static constexpr std::size_t kMostWaiting = 4096;

    void run();

    std::mutex m_lock;
    std::condition_variable m_more;
    std::condition_variable m_written;
    std::vector<Line> m_lines;
    std::size_t m_lost = 0;
    bool m_writing = false;
    bool m_ending = false;
    std::thread m_thread;  // last: it runs with the rest made
};

std::atomic<Writer*> g_writer{nullptr};

Writer& writer() {
    static Writer* const made = [] {
        Writer* const w = new Writer;  // never freed: threads log until the program's last moment
        g_writer = w;
        std::atexit([] { g_writer.load()->end(); });
        return w;
    }();
    return *made;
}
#endif

// Waits for the lines handed to the console's writing thread; nothing to wait for elsewhere.
void drain_lines() {
#if defined(__lv2ppu__)
    if (Writer* const w = g_writer.load()) {
        w->drain();
    }
#endif
}

void close_file() {
    drain_lines();
    if (g_file != nullptr) {
        std::fclose(g_file);
        g_file = nullptr;
        g_fd = -1;
    }
}

void open_file(const char* path, const char* mode) {
    close_file();
    g_written = 0;
    g_limit_told = false;
    if (path != nullptr && path[0] != '\0') {
        g_file = std::fopen(path, mode);
        g_fd = g_file != nullptr ? fileno(g_file) : -1;
    }
}

void to_file(std::string_view line) {
    if (g_file == nullptr) {
        return;
    }
#if defined(__lv2ppu__)
    if (!writer().put(line, true)) {
        write_file(line);
    }
#else
    write_file(line);
#endif
    g_written += line.size() + 1;
}

#if defined(__lv2ppu__)
void Writer::run() {
    std::vector<Line> taken;
    for (;;) {
        std::size_t lost = 0;
        {
            std::unique_lock hold(m_lock);
            m_writing = false;
            if (m_lines.empty()) {
                m_written.notify_all();
            }
            m_more.wait(hold, [this] { return !m_lines.empty() || m_ending; });
            if (m_lines.empty()) {
                return;
            }
            taken.swap(m_lines);
            lost = std::exchange(m_lost, 0);
            m_writing = true;
        }
        // g_file is changed only after a drain, with the log's lock held: not while lines wait.
        for (const Line& line : taken) {
            if (!line.to_file) {
                write_terminal(line.text);
            } else if (g_file != nullptr) {
                write_file(line.text);
            }
        }
        if (lost != 0 && g_file != nullptr) {
            write_file(
                "[warning] " + std::to_string(lost)
                + " lines are not in this log: its writes stood still too long"
            );
        }
        taken.clear();
    }
}
#endif

}  // namespace

void set_level(Level level) {
    current_level() = level;
}

Level level() {
    return current_level();
}

const std::string& home() {
    static const std::string h = find_home();
    return h;
}

std::string tidy(std::string_view text) {
    const std::string& h = home();
    std::string out(text);
    if (h.empty()) {
        return out;
    }
    for (std::size_t at = out.find(h); at != std::string::npos; at = out.find(h, at + 1)) {
        // Only the folder itself or a path in it ("/Users/ann" in "/Users/anna" is someone else).
        const std::size_t end = at + h.size();
        if (end == out.size() || out[end] == '/' || out[end] == '\\' || out[end] == ' ' || out[end] == '"' ||
            out[end] == '\'' || out[end] == ':' || out[end] == ',' || out[end] == ')') {
            out.replace(at, h.size(), "~");
        }
    }
    return out;
}

void set_file(const char* path) {
    std::scoped_lock hold(g_lock);
    open_file(path, "a");
}

fs::path session_file(const fs::path& dir, const std::string& name, int n) {
    return n == 0 ? dir / (name + ".log") : dir / (name + "." + std::to_string(n) + ".log");
}

void rotate(const fs::path& dir, const std::string& name, int keep) {
    std::error_code ec;
    if (keep <= 0) {
        fs::remove(session_file(dir, name, 0), ec);
        return;
    }
    fs::remove(session_file(dir, name, keep), ec);
    for (int n = keep - 1; n >= 0; --n) {
        const fs::path from = session_file(dir, name, n);
        if (fs::exists(from, ec)) {
            fs::rename(from, session_file(dir, name, n + 1), ec);
        }
    }
}

bool open_session(const fs::path& dir, const std::string& name, int keep) {
    std::scoped_lock hold(g_lock);
    close_file();
    std::error_code ec;
    fs::create_directories(dir, ec);
    rotate(dir, name, keep);
    open_file(session_file(dir, name, 0).string().c_str(), "w");
    return g_file != nullptr;
}

void header(std::string_view line, bool write_it) {
    const std::string text = tidy(line);
    std::scoped_lock hold(g_lock);
    g_header += text;
    g_header += '\n';
    const std::size_t n = std::min(g_header.size(), sizeof(g_header_copy));
    std::memcpy(g_header_copy, g_header.data(), n);
    g_header_length = n;
    if (write_it) {
        to_file(text);
    }
}

std::string header_text() {
    std::scoped_lock hold(g_lock);
    return g_header;
}

void write(Level level, std::string_view message) {
    std::scoped_lock hold(g_lock);
    std::string said = "[";
    said += prefix(level);
    said += "] ";
    said += message;
#if defined(__lv2ppu__)
    if (!writer().put(said, false)) {
        write_terminal(said);
    }
#else
    write_terminal(said);
#endif
#if defined(__ANDROID__)
    // The game's activity has a stderr that goes nowhere (a windowless program's is read by the
    // launcher): Android's log (logcat) has it too.
    const int priority = level == Level::Error  ? ANDROID_LOG_ERROR
                         : level == Level::Warn ? ANDROID_LOG_WARN
                         : level == Level::Info ? ANDROID_LOG_INFO
                                                : ANDROID_LOG_DEBUG;
    __android_log_print(priority, "OpenRAC", "%.*s", static_cast<int>(message.size()), message.data());
#endif
    const std::string line = tidy(said);
    g_recent.push(line);
    if (g_written >= kSessionFileLimit && level < Level::Warn) {
        if (!g_limit_told) {
            g_limit_told = true;
            to_file("[warning] this session's log reached its limit: from here only warnings and errors are written "
                    "to it (OPENRAC_LOG or a probe left on?)");
        }
        return;
    }
    to_file(line);
}

void fatal(std::string_view message) {
    write(Level::Error, message);
    drain_lines();
    const std::string reason(message);
    crash::report(reason.c_str(), crash::Kind::Fatal);
    std::exit(1);
}

int file_descriptor() {
    return g_fd;
}

std::string_view header_for_crash() {
    return std::string_view(g_header_copy, g_header_length);
}

void recent_lines(void (*emit)(const char*, std::size_t, void*), void* context) {
    g_recent.each([&](const char* text, std::size_t length) { emit(text, length, context); });
}

std::size_t recent_capacity() {
    return decltype(g_recent)::capacity();
}

}  // namespace openrac::log
