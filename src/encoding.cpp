#include "process_manager/encoding.h"

#include "process_manager/errors.h"

#include <windows.h>

#include <climits>
#include <stdexcept>

namespace process_manager {
namespace {

int checkedLength(std::size_t size) {
    if (size > static_cast<std::size_t>(INT_MAX)) {
        throw std::length_error("string too long for Win32 conversion");
    }
    return static_cast<int>(size);
}

std::wstring toWide(std::string_view utf8, DWORD flags) {
    if (utf8.empty()) {
        return {};
    }
    const int inputLength = checkedLength(utf8.size());
    const int required = ::MultiByteToWideChar(CP_UTF8, flags, utf8.data(), inputLength, nullptr, 0);
    if (required == 0) {
        throwLastError("MultiByteToWideChar");
    }
    std::wstring result(static_cast<std::size_t>(required), L'\0');
    if (::MultiByteToWideChar(CP_UTF8, flags, utf8.data(), inputLength, result.data(), required) == 0) {
        throwLastError("MultiByteToWideChar");
    }
    return result;
}

std::string toUtf8(std::wstring_view wide, DWORD flags) {
    if (wide.empty()) {
        return {};
    }
    const int inputLength = checkedLength(wide.size());
    const int required = ::WideCharToMultiByte(CP_UTF8, flags, wide.data(), inputLength, nullptr, 0, nullptr, nullptr);
    if (required == 0) {
        throwLastError("WideCharToMultiByte");
    }
    std::string result(static_cast<std::size_t>(required), '\0');
    if (::WideCharToMultiByte(CP_UTF8, flags, wide.data(), inputLength, result.data(), required, nullptr, nullptr) ==
        0) {
        throwLastError("WideCharToMultiByte");
    }
    return result;
}

}  // namespace

std::wstring utf8ToWide(std::string_view utf8) {
    return toWide(utf8, MB_ERR_INVALID_CHARS);
}

std::string wideToUtf8(std::wstring_view wide) {
    return toUtf8(wide, WC_ERR_INVALID_CHARS);
}

std::string wideToUtf8Lossy(std::wstring_view wide) {
    return toUtf8(wide, 0);
}

std::wstring utf8ToWideLossy(std::string_view utf8) {
    return toWide(utf8, 0);
}

}  // namespace process_manager
