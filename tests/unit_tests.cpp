// Unit tests: pure logic plus small Win32 pieces that do not start processes.

#include "test_framework.h"

#include "process_manager/command_line.h"
#include "process_manager/encoding.h"
#include "process_manager/errors.h"
#include "process_manager/logger.h"
#include "process_manager/process.h"
#include "process_manager/restart_policy.h"
#include "process_manager/unique_handle.h"

#include <windows.h>
#include <shellapi.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using namespace process_manager;
using std::chrono::milliseconds;

namespace {

/// Splits a command line with the system parser.
std::vector<std::wstring> splitWithSystemParser(const std::wstring& commandLine) {
    int count = 0;
    LPWSTR* argv = ::CommandLineToArgvW(commandLine.c_str(), &count);
    PM_CHECK(argv != nullptr);
    std::vector<std::wstring> result(argv, argv + count);
    ::LocalFree(argv);
    return result;
}

std::filesystem::path uniqueTempPath(const wchar_t* stem) {
    wchar_t buffer[MAX_PATH + 1];
    const DWORD length = ::GetTempPathW(MAX_PATH + 1, buffer);
    PM_CHECK(length > 0);
    return std::filesystem::path(buffer) / (std::wstring(stem) + L"-" + std::to_wstring(::GetCurrentProcessId()) +
                                            L"-" + std::to_wstring(::GetTickCount64()));
}

std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

// ----- command line ------------------------------------------------------------

PM_TEST(quote_argument_leaves_simple_arguments_unchanged) {
    PM_CHECK(quoteArgument(L"plain") == L"plain");
    PM_CHECK(quoteArgument(L"C:\\dir\\file.txt") == L"C:\\dir\\file.txt");
}

PM_TEST(quote_argument_handles_spaces_quotes_and_backslashes) {
    PM_CHECK(quoteArgument(L"") == L"\"\"");
    PM_CHECK(quoteArgument(L"with space") == L"\"with space\"");
    PM_CHECK(quoteArgument(L"say \"hi\"") == L"\"say \\\"hi\\\"\"");
    PM_CHECK(quoteArgument(L"C:\\dir with space\\") == L"\"C:\\dir with space\\\\\"");
    PM_CHECK(quoteArgument(L"a\\\\\"b") == L"\"a\\\\\\\\\\\"b\"");
}

PM_TEST(build_command_line_round_trips_through_command_line_to_argv) {
    const std::vector<std::wstring> arguments = {
        L"plain",
        L"with space",
        L"",
        L"quote\"inside",
        L"trailing\\",
        L"trailing space\\",
        L"back\\\\slash \\\"mix",
        L"tab\there",
        L"\"",
        L"\\\\server\\share\\x",
        L"\u00DCn\u00EFc\u00F8d\u00E9 \u6D4B\u8BD5 \U0001F600",
    };
    const std::wstring executable = L"C:\\Program Files\\Some App\\app.exe";
    const std::wstring commandLine = buildCommandLine(executable, arguments);

    const std::vector<std::wstring> parsed = splitWithSystemParser(commandLine);
    PM_CHECK_EQ(parsed.size(), arguments.size() + 1);
    PM_CHECK(parsed[0] == executable);
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        PM_CHECK(parsed[i + 1] == arguments[i]);
    }
}

PM_TEST(build_command_line_rejects_invalid_executables) {
    PM_CHECK_THROWS(buildCommandLine(L"", {}), std::invalid_argument);
    PM_CHECK_THROWS(buildCommandLine(L"bad\"name.exe", {}), std::invalid_argument);
}

PM_TEST(first_token_follows_create_process_rules) {
    PM_CHECK(firstToken(L"\"C:\\Program Files\\a.exe\" -x") == L"C:\\Program Files\\a.exe");
    PM_CHECK(firstToken(L"notepad.exe file.txt") == L"notepad.exe");
    PM_CHECK(firstToken(L"tool\targ") == L"tool");
    PM_CHECK(firstToken(L"\"unterminated path") == L"unterminated path");
    PM_CHECK(firstToken(L"") == L"");
}

PM_TEST(launch_spec_from_arguments_quotes_everything) {
    const LaunchSpec spec = LaunchSpec::fromArguments(L"C:\\my tools\\x.exe", {L"a b", L"c"});
    PM_CHECK(spec.commandLine == L"\"C:\\my tools\\x.exe\" \"a b\" c");
    PM_CHECK(spec.applicationPath.empty());
    PM_CHECK(spec.workingDirectory.empty());
    PM_CHECK(LaunchSpec::fromCommandLine(L"cmd /c exit 3").commandLine == L"cmd /c exit 3");
}

PM_TEST(process_rejects_invalid_launch_specs_before_launching) {
    PM_CHECK_THROWS(Process(LaunchSpec{}), std::invalid_argument);
    LaunchSpec withNul;
    withNul.commandLine = std::wstring(L"a.exe") + L'\0' + L"x";
    PM_CHECK_THROWS(Process(withNul), std::invalid_argument);
    PM_CHECK_THROWS(Process(LaunchSpec::fromCommandLine(std::wstring(40000, L'a'))), std::invalid_argument);
}

PM_TEST(attach_rejects_pid_zero_and_self) {
    PM_CHECK_THROWS(Process(AttachTo{0}), std::invalid_argument);
    PM_CHECK_THROWS(Process(AttachTo{::GetCurrentProcessId()}), std::invalid_argument);
}

// ----- encoding ----------------------------------------------------------------

PM_TEST(utf8_round_trip_including_non_bmp_characters) {
    const std::wstring wide = L"ASCII \u00E9\u00E8 \u6D4B\u8BD5 \U0001F600";
    const std::string utf8 = wideToUtf8(wide);
    PM_CHECK(utf8 == "ASCII \xC3\xA9\xC3\xA8 \xE6\xB5\x8B\xE8\xAF\x95 \xF0\x9F\x98\x80");
    PM_CHECK(utf8ToWide(utf8) == wide);
    PM_CHECK(utf8ToWide("").empty());
    PM_CHECK(wideToUtf8(L"").empty());
}

PM_TEST(strict_conversions_reject_malformed_input) {
    PM_CHECK_THROWS(utf8ToWide("\xC3\x28"), Win32Error);
    const std::wstring unpairedSurrogate(1, static_cast<wchar_t>(0xD800));
    PM_CHECK_THROWS(wideToUtf8(unpairedSurrogate), Win32Error);
    try {
        (void)utf8ToWide("\xFF");
        PM_FAIL("expected Win32Error");
    } catch (const Win32Error& error) {
        PM_CHECK_EQ(error.win32Error(), static_cast<DWORD>(ERROR_NO_UNICODE_TRANSLATION));
    }
}

PM_TEST(lossy_conversions_replace_invalid_input) {
    const std::string utf8 = wideToUtf8Lossy(std::wstring(L"a") + static_cast<wchar_t>(0xD800) + L"b");
    PM_CHECK(utf8 ==
             "a\xEF\xBF\xBD"
             "b");
    PM_CHECK(utf8ToWideLossy("a\xFF"
                             "b") ==
             L"a\uFFFD"
             L"b");
}

// ----- restart policy and exit classification ----------------------------------

PM_TEST(exit_codes_are_classified_without_claiming_more_than_they_show) {
    PM_CHECK(classifyExitCode(0) == ExitKind::Success);
    PM_CHECK(classifyExitCode(1) == ExitKind::Failure);
    PM_CHECK(classifyExitCode(0x4D5A) == ExitKind::Failure);
    PM_CHECK(classifyExitCode(0x80000003u) == ExitKind::Failure);
    PM_CHECK(classifyExitCode(0xC0000005u) == ExitKind::AbnormalTermination);
    PM_CHECK(classifyExitCode(0xC0000409u) == ExitKind::AbnormalTermination);
    PM_CHECK(classifyExitCode(0xFFFFFFFFu) == ExitKind::AbnormalTermination);
}

PM_TEST(restart_modes_decide_by_exit_kind) {
    PM_CHECK(!shouldRestart(RestartMode::Never, ExitKind::AbnormalTermination));
    PM_CHECK(!shouldRestart(RestartMode::OnFailure, ExitKind::Success));
    PM_CHECK(shouldRestart(RestartMode::OnFailure, ExitKind::Failure));
    PM_CHECK(shouldRestart(RestartMode::OnFailure, ExitKind::AbnormalTermination));
    PM_CHECK(shouldRestart(RestartMode::Always, ExitKind::Success));
}

PM_TEST(restart_delay_doubles_and_is_capped) {
    RestartPolicy policy;
    policy.initialDelay = milliseconds(100);
    policy.maxDelay = milliseconds(1000);
    PM_CHECK(restartDelay(policy, 1) == milliseconds(100));
    PM_CHECK(restartDelay(policy, 2) == milliseconds(200));
    PM_CHECK(restartDelay(policy, 4) == milliseconds(800));
    PM_CHECK(restartDelay(policy, 5) == milliseconds(1000));
    PM_CHECK(restartDelay(policy, 1000000) == milliseconds(1000));

    policy.initialDelay = milliseconds(0);
    PM_CHECK(restartDelay(policy, 10) == milliseconds(0));

    policy.initialDelay = milliseconds(-5);
    policy.maxDelay = milliseconds(-1);
    PM_CHECK(restartDelay(policy, 3) == milliseconds(0));

    policy.initialDelay = milliseconds(5000);
    policy.maxDelay = milliseconds(1000);
    PM_CHECK(restartDelay(policy, 1) == milliseconds(1000));

    policy.initialDelay = milliseconds::max() / 4;
    policy.maxDelay = milliseconds::max();
    PM_CHECK(restartDelay(policy, 100) == milliseconds::max());
}

// ----- handles and errors -------------------------------------------------------

PM_TEST(unique_handle_normalises_invalid_values_and_closes_once) {
    PM_CHECK(!UniqueHandle());
    PM_CHECK(!UniqueHandle(INVALID_HANDLE_VALUE));

    HANDLE raw = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    PM_CHECK(raw != nullptr);
    UniqueHandle first(raw);
    PM_CHECK(first.get() == raw);

    UniqueHandle second(std::move(first));
    PM_CHECK(!first);
    PM_CHECK(second.get() == raw);

    UniqueHandle third;
    third = std::move(second);
    PM_CHECK(!second);
    PM_CHECK(third.get() == raw);

    third.reset(raw);  // resetting to the owned value must not close it
    DWORD flags = 0;
    PM_CHECK(::GetHandleInformation(raw, &flags));

    third.reset();
    PM_CHECK(!third);
    // Single-threaded test: the closed value cannot have been reused yet.
    PM_CHECK(!::GetHandleInformation(raw, &flags));
}

PM_TEST(win32_error_keeps_code_and_operation) {
    try {
        ::SetLastError(ERROR_FILE_NOT_FOUND);
        throwLastError("SomeOperation");
    } catch (const Win32Error& error) {
        PM_CHECK_EQ(error.win32Error(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
        PM_CHECK(error.code().category() == std::system_category());
        PM_CHECK(std::string(error.what()).find("SomeOperation") != std::string::npos);
    }
}

// ----- logger ------------------------------------------------------------------

PM_TEST(file_logger_writes_utf8_lines_and_appends) {
    const std::filesystem::path path = uniqueTempPath(L"pm-log") += L".log";
    {
        FileLogger logger(path);
        logger.write(LogLevel::Info, L"src", L"first \u00E9");
    }
    {
        FileLogger logger(path);  // reopening must append, not truncate
        logger.write(LogLevel::Error, L"src", L"second");
        PM_CHECK_EQ(logger.failedWrites(), 0u);
    }
    const std::string content = readFile(path);
    std::filesystem::remove(path);
    PM_CHECK(content.find("[INFO] [src] first \xC3\xA9\r\n") != std::string::npos);
    PM_CHECK(content.find("[ERROR] [src] second\r\n") != std::string::npos);
    PM_CHECK(content.find("first") < content.find("second"));
}

PM_TEST(file_logger_is_safe_for_concurrent_writers) {
    const std::filesystem::path path = uniqueTempPath(L"pm-log-mt") += L".log";
    constexpr int kThreads = 8;
    constexpr int kLines = 200;
    {
        FileLogger logger(path);
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&logger, t] {
                for (int i = 0; i < kLines; ++i) {
                    logger.write(LogLevel::Info, L"t" + std::to_wstring(t), L"line " + std::to_wstring(i) + L" end");
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        PM_CHECK_EQ(logger.failedWrites(), 0u);
    }
    std::ifstream in(path, std::ios::binary);
    std::string line;
    int lines = 0;
    while (std::getline(in, line)) {
        ++lines;
        // Every line must be complete: no interleaving inside a line.
        PM_CHECK(line.size() > 4 && line.compare(line.size() - 5, 5, " end\r") == 0);
    }
    in.close();
    std::filesystem::remove(path);
    PM_CHECK_EQ(lines, kThreads * kLines);
}

PM_TEST(file_logger_reports_open_failure) {
    const std::filesystem::path path = uniqueTempPath(L"pm-missing-dir") / L"log.txt";
    try {
        FileLogger logger(path);
        PM_FAIL("expected Win32Error");
    } catch (const Win32Error& error) {
        PM_CHECK_EQ(error.win32Error(), static_cast<DWORD>(ERROR_PATH_NOT_FOUND));
    }
}

int main(int argc, char** argv) {
    return pmtest::run(argc, argv);
}
