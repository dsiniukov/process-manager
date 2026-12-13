#include "process_manager/logger.h"

#include "process_manager/encoding.h"
#include "process_manager/errors.h"

#include <cstdio>
#include <string>

namespace process_manager {

const wchar_t* toString(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Info:
        return L"INFO";
    case LogLevel::Warning:
        return L"WARN";
    case LogLevel::Error:
        return L"ERROR";
    }
    return L"?";
}

FileLogger::FileLogger(std::filesystem::path path) : path_(std::move(path)) {
    // FILE_APPEND_DATA without FILE_WRITE_DATA: every WriteFile goes to the end of
    // the file. Readers and other appenders are allowed to share the file.
    file_.reset(::CreateFileW(path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file_) {
        throwLastError("CreateFileW (log file)");
    }
}

void FileLogger::write(LogLevel level, std::wstring_view source, std::wstring_view message) noexcept {
    try {
        SYSTEMTIME now{};
        ::GetLocalTime(&now);
        char timestamp[32];
        std::snprintf(timestamp, sizeof(timestamp), "%04u-%02u-%02u %02u:%02u:%02u.%03u ",
                      static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
                      static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
                      static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond),
                      static_cast<unsigned>(now.wMilliseconds));

        std::wstring text;
        text.reserve(source.size() + message.size() + 16);
        text += L'[';
        text += toString(level);
        text += L"] [";
        text += source;
        text += L"] ";
        text += message;

        std::string line(timestamp);
        line += wideToUtf8Lossy(text);
        line += "\r\n";

        std::lock_guard<std::mutex> lock(mutex_);
        DWORD written = 0;
        if (!::WriteFile(file_.get(), line.data(), static_cast<DWORD>(line.size()), &written, nullptr)) {
            recordFailure(::GetLastError());
        } else if (written != line.size()) {
            recordFailure(ERROR_WRITE_FAULT);
        }
    } catch (...) {
        // Formatting can only fail on allocation; count it like an I/O failure.
        recordFailure(ERROR_NOT_ENOUGH_MEMORY);
    }
}

void FileLogger::recordFailure(unsigned long error) noexcept {
    if (failedWrites_.fetch_add(1) == 0) {
        wchar_t message[160];
        std::swprintf(message, sizeof(message) / sizeof(message[0]),
                      L"process_manager: FileLogger write failed (Win32 error %lu); "
                      L"further failures are only counted.\n",
                      error);
        ::OutputDebugStringW(message);
    }
}

}  // namespace process_manager
