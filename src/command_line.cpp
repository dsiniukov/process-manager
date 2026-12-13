#include "process_manager/command_line.h"

#include <stdexcept>

namespace process_manager {

std::wstring quoteArgument(std::wstring_view argument) {
    if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
        return std::wstring(argument);
    }

    // Rules of CommandLineToArgvW / the MSVC runtime: backslashes are literal unless
    // they precede a double quote. 2n backslashes + quote -> n backslashes and a
    // delimiter; 2n+1 backslashes + quote -> n backslashes and a literal quote.
    std::wstring quoted;
    quoted.reserve(argument.size() + 2);
    quoted.push_back(L'"');
    for (std::size_t i = 0;; ++i) {
        std::size_t backslashes = 0;
        while (i < argument.size() && argument[i] == L'\\') {
            ++backslashes;
            ++i;
        }
        if (i == argument.size()) {
            // Double the trailing backslashes so the closing quote stays a delimiter.
            quoted.append(backslashes * 2, L'\\');
            break;
        }
        if (argument[i] == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
        } else {
            quoted.append(backslashes, L'\\');
            quoted.push_back(argument[i]);
        }
    }
    quoted.push_back(L'"');
    return quoted;
}

std::wstring buildCommandLine(std::wstring_view executable, const std::vector<std::wstring>& arguments) {
    if (executable.empty()) {
        throw std::invalid_argument("executable must not be empty");
    }
    if (executable.find(L'"') != std::wstring_view::npos) {
        throw std::invalid_argument("executable path must not contain a double quote");
    }
    // argv[0] is parsed without backslash escaping, so plain quoting is exact.
    std::wstring commandLine;
    commandLine.push_back(L'"');
    commandLine.append(executable);
    commandLine.push_back(L'"');
    for (const std::wstring& argument : arguments) {
        commandLine.push_back(L' ');
        commandLine += quoteArgument(argument);
    }
    return commandLine;
}

std::wstring firstToken(std::wstring_view commandLine) {
    if (!commandLine.empty() && commandLine.front() == L'"') {
        const std::size_t closing = commandLine.find(L'"', 1);
        return std::wstring(
            commandLine.substr(1, closing == std::wstring_view::npos ? std::wstring_view::npos : closing - 1));
    }
    const std::size_t end = commandLine.find_first_of(L" \t");
    return std::wstring(commandLine.substr(0, end));
}

}  // namespace process_manager
