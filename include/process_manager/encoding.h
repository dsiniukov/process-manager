// UTF-8 <-> UTF-16 conversion helpers.
//
// The library uses UTF-16 (std::wstring) for everything passed to Win32, because
// the Unicode ("W") API is the only one that handles arbitrary paths and arguments.
// These helpers convert at the boundary for callers that hold UTF-8 text. They do
// not depend on the C locale or on the active ANSI code page.
#pragma once

#include <string>
#include <string_view>

namespace process_manager {

/// Converts UTF-8 to UTF-16. Throws Win32Error (ERROR_NO_UNICODE_TRANSLATION) on
/// malformed input.
[[nodiscard]] std::wstring utf8ToWide(std::string_view utf8);

/// Converts UTF-16 to UTF-8. Throws Win32Error (ERROR_NO_UNICODE_TRANSLATION) on
/// unpaired surrogates.
[[nodiscard]] std::string wideToUtf8(std::wstring_view wide);

/// Converts UTF-16 to UTF-8, replacing unpaired surrogates with U+FFFD. Intended
/// for diagnostics, where losing a character is better than losing the message.
[[nodiscard]] std::string wideToUtf8Lossy(std::wstring_view wide);

/// Converts UTF-8 to UTF-16, replacing malformed sequences with U+FFFD.
[[nodiscard]] std::wstring utf8ToWideLossy(std::string_view utf8);

}  // namespace process_manager
