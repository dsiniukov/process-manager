// Restart policy and exit classification (pure logic, no Win32 calls).
#pragma once

#include <chrono>
#include <cstdint>

namespace process_manager {

/// How an exit code is interpreted. This is a heuristic: Windows does not record
/// *why* a process ended, only the 32-bit exit code.
enum class ExitKind {
    /// Exit code 0.
    Success,
    /// Any other code below 0xC0000000. The program reported an error itself
    /// (or someone terminated it with such a code).
    Failure,
    /// Code in the NTSTATUS error range 0xC0000000-0xFFFFFFFF, for example
    /// 0xC0000005 (access violation) or 0xC0000409 (fail-fast). This is what an
    /// unhandled exception produces, but a program can also return such a value
    /// deliberately, so it is evidence of a crash rather than proof.
    AbnormalTermination,
};

enum class RestartMode {
    /// Never restart automatically.
    Never,
    /// Restart when the exit kind is Failure or AbnormalTermination.
    OnFailure,
    /// Restart after every unrequested exit, including exit code 0. This matches
    /// the original 2014 task ("in case of crash or exit it must restart").
    Always,
};

/// Controls automatic restarts after a process exits without stop() being called.
struct RestartPolicy {
    RestartMode mode = RestartMode::Always;

    /// Maximum number of consecutive automatic restart attempts (successful or
    /// failed launches) before the Process gives up and enters ProcessStatus::Failed.
    /// 0 disables automatic restarts (same effect as RestartMode::Never).
    unsigned maxConsecutiveRestarts = 10;

    /// Delay before the first restart attempt; doubled for every further
    /// consecutive attempt and capped at maxDelay.
    std::chrono::milliseconds initialDelay{500};
    std::chrono::milliseconds maxDelay{30000};

    /// A process that ran at least this long before exiting is considered stable:
    /// the consecutive-attempt counter is reset before the next restart.
    std::chrono::milliseconds stableRunTime{10000};
};

/// Classifies a process exit code; see ExitKind.
[[nodiscard]] ExitKind classifyExitCode(std::uint32_t exitCode) noexcept;

/// Whether `mode` asks for a restart after an exit of kind `kind`.
[[nodiscard]] bool shouldRestart(RestartMode mode, ExitKind kind) noexcept;

/// Delay before consecutive restart attempt `attempt` (1-based):
/// initialDelay * 2^(attempt - 1), capped at maxDelay. Negative durations are
/// treated as zero.
[[nodiscard]] std::chrono::milliseconds restartDelay(const RestartPolicy& policy, unsigned attempt) noexcept;

[[nodiscard]] const wchar_t* toString(ExitKind kind) noexcept;

}  // namespace process_manager
