#include "process_manager/restart_policy.h"

#include <algorithm>

namespace process_manager {

ExitKind classifyExitCode(std::uint32_t exitCode) noexcept {
    if (exitCode == 0) {
        return ExitKind::Success;
    }
    // NTSTATUS severity "error" (top two bits set), e.g. 0xC0000005.
    if ((exitCode & 0xC0000000u) == 0xC0000000u) {
        return ExitKind::AbnormalTermination;
    }
    return ExitKind::Failure;
}

bool shouldRestart(RestartMode mode, ExitKind kind) noexcept {
    switch (mode) {
    case RestartMode::Never:
        return false;
    case RestartMode::OnFailure:
        return kind != ExitKind::Success;
    case RestartMode::Always:
        return true;
    }
    return false;
}

std::chrono::milliseconds restartDelay(const RestartPolicy& policy, unsigned attempt) noexcept {
    using std::chrono::milliseconds;
    const milliseconds cap = std::max(policy.maxDelay, milliseconds::zero());
    milliseconds delay = std::clamp(policy.initialDelay, milliseconds::zero(), cap);
    for (unsigned i = 1; i < attempt && delay < cap; ++i) {
        // Compare against cap / 2 first so that doubling can never overflow.
        delay = (delay.count() > cap.count() / 2) ? cap : delay * 2;
    }
    return delay;
}

const wchar_t* toString(ExitKind kind) noexcept {
    switch (kind) {
    case ExitKind::Success:
        return L"success";
    case ExitKind::Failure:
        return L"failure";
    case ExitKind::AbnormalTermination:
        return L"abnormal termination";
    }
    return L"unknown";
}

}  // namespace process_manager
