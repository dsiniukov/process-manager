// Pluggable diagnostics for Process.
#pragma once

#include "process_manager/unique_handle.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string_view>

namespace process_manager {

enum class LogLevel { Info, Warning, Error };

[[nodiscard]] const wchar_t* toString(LogLevel level) noexcept;

/// Destination for lifecycle diagnostics. Implement it to route messages elsewhere
/// (Windows Event Log, a test buffer, ...).
///
/// Contract for implementations:
/// - write() may be called concurrently from several threads (a Process logs from
///   its watchdog thread and from threads calling control methods).
/// - Process never calls write() while it holds one of its internal locks, so an
///   implementation may take its own locks freely. It should still be quick: it runs
///   on the thread that performed the operation or on the watchdog thread, where it
///   delays callbacks.
/// - write() should not call back into the Process that is logging; it may be called
///   while that Process is being destroyed.
/// - Exceptions thrown by write() are caught and discarded by Process.
class Logger {
public:
    virtual ~Logger() = default;
    /// `source` identifies the emitting Process (ProcessOptions::name).
    virtual void write(LogLevel level, std::wstring_view source, std::wstring_view message) = 0;
};

/// Appends one UTF-8 line per message to a file:
/// `YYYY-MM-DD HH:MM:SS.mmm [LEVEL] [source] message` (local time, CRLF line end).
///
/// - The file is created if missing and always appended to, never truncated.
/// - Several Process objects may share one FileLogger; writes are serialised and each
///   line is written with a single WriteFile call.
/// - write() never throws. A failed write is counted (failedWrites()) and the first
///   failure is reported with OutputDebugStringW, so I/O errors are not invisible.
class FileLogger final : public Logger {
public:
    /// Opens (or creates) `path` for appending. The parent directory must exist.
    /// Throws Win32Error if the file cannot be opened.
    explicit FileLogger(std::filesystem::path path);

    FileLogger(const FileLogger&) = delete;
    FileLogger& operator=(const FileLogger&) = delete;

    void write(LogLevel level, std::wstring_view source, std::wstring_view message) noexcept override;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] std::uint64_t failedWrites() const noexcept { return failedWrites_.load(); }

private:
    void recordFailure(unsigned long error) noexcept;

    std::filesystem::path path_;
    UniqueHandle file_;
    std::mutex mutex_;
    std::atomic<std::uint64_t> failedWrites_{0};
};

}  // namespace process_manager
