// Faster Objects FO4: the plugin's own log.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Log.h"

#include "core/Paths.h"

#include <Windows.h>

#include <algorithm>
#include <vector>

namespace fobj {
namespace {
constexpr std::size_t kMaxBuffered = 4u << 20;  // lines kept while the file cannot be written

char LevelLetter(LogLevel level) {
    switch (level) {
    case LogLevel::Debug: return 'D';
    case LogLevel::Info: return 'I';
    case LogLevel::Warn: return 'W';
    default: return 'E';
    }
}
}  // namespace

Logger::~Logger() { Close(); }

bool Logger::Open(const std::filesystem::path& folder, std::wstring_view base, std::string_view header, const Options& options) {
    {
        std::scoped_lock write(writeLock_);
        std::scoped_lock guard(lock_);
        if (file_) return true;
        options_ = options;
        minimum_.store(options.minimum, std::memory_order_relaxed);
        std::error_code error;
        std::filesystem::create_directories(folder, error);
        const auto current = folder / (std::wstring(base) + L".log");
        const auto previous = folder / (std::wstring(base) + L".1.log");
        // The previous session's log is kept (lesson: logs lost); a failed rotation only means it is overwritten.
        if (GetFileAttributesW(current.c_str()) != INVALID_FILE_ATTRIBUTES)
            MoveFileExW(current.c_str(), previous.c_str(), MOVEFILE_REPLACE_EXISTING);
        HANDLE file = CreateFileW(current.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        file_ = file;
        path_ = current;
        std::string first(header);
        first += "\r\n";
        buffer_.insert(0, first);  // the header is the first line, before anything logged before Open
        lines_.fetch_add(1, std::memory_order_relaxed);
        stop_ = false;
    }
    FlushNow();
    if (options.flushThread) flusher_ = std::thread([this] { FlushThread(); });
    return true;
}

void Logger::Close() {
    {
        std::scoped_lock guard(lock_);
        stop_ = true;
    }
    wake_.notify_all();
    if (flusher_.joinable()) flusher_.join();
    FlushNow();
    std::scoped_lock write(writeLock_);
    std::scoped_lock guard(lock_);
    if (file_) CloseHandle(static_cast<HANDLE>(file_));
    file_ = nullptr;
}

namespace {
void WriteAll(void* file, const std::string& text) noexcept {
    std::size_t done = 0;
    while (done < text.size()) {
        DWORD written = 0;
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(text.size() - done, 1u << 20));
        if (!WriteFile(static_cast<HANDLE>(file), text.data() + done, chunk, &written, nullptr) || written == 0) break;
        done += written;
    }
}
}  // namespace

// The buffer is taken under lock_ and written under writeLock_ only, so a slow disk never holds up a thread that logs
// (the main thread logs at the safe point).
void Logger::FlushNow() noexcept {
    try {
        std::scoped_lock write(writeLock_);
        std::string pending;
        void* file = nullptr;
        {
            std::scoped_lock guard(lock_);
            if (!file_ || buffer_.empty()) return;  // before Open the lines wait in memory
            pending.swap(buffer_);
            file = file_;
        }
        WriteAll(file, pending);
    } catch (...) {
    }
}

void Logger::FlushAtExit() noexcept {
    std::unique_lock write(writeLock_, std::try_to_lock);
    if (!write.owns_lock()) return;
    std::unique_lock guard(lock_, std::try_to_lock);
    if (!guard.owns_lock() || !file_ || buffer_.empty()) return;
    WriteAll(file_, buffer_);
    buffer_.clear();
}

void Logger::SetCountersProvider(std::function<std::string()> provider) {
    std::scoped_lock guard(lock_);
    counters_ = std::move(provider);
}

std::filesystem::path Logger::FilePath() const {
    std::scoped_lock guard(lock_);
    return path_;
}

void Logger::Write(LogLevel level, std::string_view message) noexcept {
    if (level < minimum_.load(std::memory_order_relaxed)) return;
    try {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        auto line = std::format("[{:02}:{:02}:{:02}.{:03}] [{:5}] [{}] {}\r\n", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
                                GetCurrentThreadId(), LevelLetter(level), message);
        {
            std::scoped_lock guard(lock_);
            if (buffer_.size() + line.size() > kMaxBuffered) return;  // the disk is gone: keep the earliest lines
            buffer_ += line;
            lines_.fetch_add(1, std::memory_order_relaxed);
        }
        if (level >= LogLevel::Warn) FlushNow();  // lesson: flush on every warning
    } catch (...) {
    }
}

void Logger::FlushThread() {
    auto nextCounters = std::chrono::steady_clock::now() + options_.countersInterval;
    std::unique_lock guard(lock_);
    while (!stop_) {
        wake_.wait_for(guard, options_.flushInterval, [this] { return stop_; });
        guard.unlock();
        FlushNow();
        guard.lock();
        if (stop_ || options_.countersInterval.count() <= 0 || !counters_) continue;
        const auto now = std::chrono::steady_clock::now();
        if (now < nextCounters) continue;
        nextCounters = now + options_.countersInterval;
        auto provider = counters_;
        guard.unlock();
        std::string line;
        try {
            line = provider();
        } catch (...) {
            line.clear();
        }
        if (!line.empty() && line != lastCounters_) {  // an idle game repeats nothing
            lastCounters_ = line;
            Write(LogLevel::Info, "[Counters] " + line);
        }
        guard.lock();
    }
}

bool Logger::First(std::string_view reason, std::uint32_t cell) noexcept {
    try {
        std::scoped_lock guard(rateLock_);
        auto& state = reasons_[std::string(reason)];
        if (state.cells.contains(cell)) {
            ++state.suppressed;
            return false;
        }
        if (state.cells.size() >= options_.maxCellsPerReason) {
            ++state.suppressed;
            if (!state.capNoted) {
                state.capNoted = true;
                // Outside rateLock_ would be nicer, but Write takes only lock_.
                Write(LogLevel::Info, std::format("further cells for '{}' are counted, not logged", reason));
            }
            return false;
        }
        state.cells.insert(cell);
        return true;
    } catch (...) {
        return false;
    }
}

std::uint64_t Logger::Suppressed(std::string_view reason) const {
    std::scoped_lock guard(rateLock_);
    const auto it = reasons_.find(std::string(reason));
    return it == reasons_.end() ? 0 : it->second.suppressed;
}

std::string Logger::SuppressedSummary() const {
    std::vector<std::pair<std::string, std::uint64_t>> items;
    {
        std::scoped_lock guard(rateLock_);
        for (const auto& [reason, state] : reasons_)
            if (state.suppressed) items.emplace_back(reason, state.suppressed);
    }
    std::ranges::sort(items);
    std::string out;
    for (const auto& [reason, count] : items) out += std::format("{}{}={}", out.empty() ? "" : " ", reason, count);
    return out;
}

void Logger::ResetRateLimits() {
    std::scoped_lock guard(rateLock_);
    reasons_.clear();
}

Logger& Log() {
    static Logger* instance = new Logger();  // never deleted: see Log.h
    return *instance;
}

}  // namespace fobj
