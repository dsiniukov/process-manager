// Building and inspecting Windows command lines.
//
// Windows passes a single command-line string to a new process; the child splits it
// into arguments itself. These helpers produce strings that CommandLineToArgvW() and
// the Microsoft C/C++ runtime split back into exactly the original arguments.
// The functions are pure string manipulation and do not call Win32.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace process_manager {

/// Quotes one argument (argv[1] and later) so that it round-trips through
/// CommandLineToArgvW()/the MSVC runtime unchanged: spaces, tabs, quotes, trailing
/// backslashes and empty strings are all preserved. Arguments without special
/// characters are returned unchanged.
[[nodiscard]] std::wstring quoteArgument(std::wstring_view argument);

/// Builds "\"executable\" arg1 arg2 ...". The executable (argv[0]) is always quoted,
/// so paths with spaces are not ambiguous. Throws std::invalid_argument if the
/// executable is empty or contains a double quote (not a valid file-name character).
[[nodiscard]] std::wstring buildCommandLine(std::wstring_view executable, const std::vector<std::wstring>& arguments);

/// Returns argv[0] of a command line using the rules CreateProcessW and
/// CommandLineToArgvW apply to the first token: a leading quoted section up to the
/// next quote, otherwise everything up to the first space or tab.
[[nodiscard]] std::wstring firstToken(std::wstring_view commandLine);

}  // namespace process_manager
