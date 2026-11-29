// Faster Objects FO4: the plugin's own log. Lessons (report 4 "Logs", checklist 19): periodic flush, flush on every
// warning, previous session kept, first line names the plugin version, DLL size + SHA-256 and the game runtime, each
// refusal once per cell, and a counters line every N seconds.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace fobj {

enum class LogLevel : std::uint8_t { Debug, Info, Warn, Error };

class Logger {
public:
    struct Options {
        std::chrono::milliseconds flushInterval{1000};  // lesson: 1 s periodic flush
        std::chrono::seconds countersInterval{30};      // 0: no counters line
        LogLevel minimum{LogLevel::Info};
        std::size_t maxCellsPerReason{4096};
        // false: no flush thread; lines reach the file on a warning, FlushNow or Close. For a log opened and closed again while F4SE loads the plugin: on OG that runs
        // under the Windows loader lock, where a new thread cannot start, so Close's join would never return.
        bool flushThread{true};
    };

    Logger() = default;
    ~Logger();  // Close(); never runs for the plugin's own instance (leaked on purpose, see Log.cpp)
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // Rotates <folder>/<base>.log to <base>.1.log (the previous session), opens a new <base>.log and writes `header` as
    // its first line, then everything logged before Open. False (and the log stays in memory) when the folder or the
    // file cannot be used.
    bool Open(const std::filesystem::path& folder, std::wstring_view base, std::string_view header, const Options& options);
    void Close();  // final flush, stops the flush thread (it joins: under the loader lock only for a log opened with flushThread=false)
    void FlushNow() noexcept;
    // DLL_PROCESS_DETACH: writes the buffer only when no other (possibly terminated) thread holds the lock.
    void FlushAtExit() noexcept;
    void SetCountersProvider(std::function<std::string()> provider);
    void SetMinimum(LogLevel level) noexcept { minimum_.store(level, std::memory_order_relaxed); }
    std::filesystem::path FilePath() const;

    void Write(LogLevel level, std::string_view message) noexcept;
    template <class... A>
    void Info(std::format_string<A...> f, A&&... a) noexcept { Format(LogLevel::Info, f, std::forward<A>(a)...); }
    template <class... A>
    void Warn(std::format_string<A...> f, A&&... a) noexcept { Format(LogLevel::Warn, f, std::forward<A>(a)...); }
    template <class... A>
    void Error(std::format_string<A...> f, A&&... a) noexcept { Format(LogLevel::Error, f, std::forward<A>(a)...); }
    template <class... A>
    void Debug(std::format_string<A...> f, A&&... a) noexcept { Format(LogLevel::Debug, f, std::forward<A>(a)...); }

    // Rate limit: true the first time a (reason, cell) pair is seen this session; later calls count as suppressed.
    // cell 0 = "no cell" (the reason is then logged once in all).
    bool First(std::string_view reason, std::uint32_t cell) noexcept;
    template <class... A>
    void Once(LogLevel level, std::string_view reason, std::uint32_t cell, std::format_string<A...> f, A&&... a) noexcept {
        if (First(reason, cell)) Format(level, f, std::forward<A>(a)...);
    }
    std::uint64_t Suppressed(std::string_view reason) const;
    std::string SuppressedSummary() const;  // "reason=count ..." for the counters line
    void ResetRateLimits();                 // at load start: a new session of cells

    std::uint64_t LinesWritten() const noexcept { return lines_.load(std::memory_order_relaxed); }

private:
    template <class... A>
    void Format(LogLevel level, std::format_string<A...> f, A&&... a) noexcept {
        if (level < minimum_.load(std::memory_order_relaxed)) return;
        try {
            Write(level, std::format(f, std::forward<A>(a)...));
        } catch (...) {
            Write(level, "(log message could not be formatted)");
        }
    }
    void FlushThread();

    mutable std::mutex lock_;  // buffer_, file_ (with writeLock_), path_, options_, counters_
    std::mutex writeLock_;     // the file write itself (taken before lock_)
    std::condition_variable wake_;
    std::string buffer_;
    void* file_{nullptr};  // HANDLE
    std::filesystem::path path_;
    Options options_{};
    std::atomic<LogLevel> minimum_{LogLevel::Info};
    std::thread flusher_;
    bool stop_{false};
    std::function<std::string()> counters_;
    std::string lastCounters_;
    std::atomic<std::uint64_t> lines_{0};

    struct ReasonState {
        std::unordered_set<std::uint32_t> cells;
        std::uint64_t suppressed{0};
        bool capNoted{false};
    };
    mutable std::mutex rateLock_;
    std::unordered_map<std::string, ReasonState> reasons_;
};

// The plugin's logger (allocated once and never freed: its flush thread must outlive static destruction).
Logger& Log();

}  // namespace fobj
