// Integration tests against real Windows processes. Every process started, stopped,
// suspended or attached to here is an instance of pm_test_child.exe that the test
// itself launched. Waits are event-driven with explicit upper bounds (kWait).

#include "test_support.h"

#include "process_manager/encoding.h"

#include <fstream>
#include <future>
#include <iterator>

using namespace process_manager;
using namespace pmtest;

namespace {

ProcessOptions optionsWith(EventRecorder& recorder, RestartPolicy restart) {
    ProcessOptions options;
    options.restart = restart;
    options.callbacks = recorder.callbacks();
    options.name = L"test";
    return options;
}

std::vector<std::wstring> holdArgs(const NamedEvent& ready, const NamedEvent& hold) {
    return {L"--ready-event", ready.name(), L"--hold-event", hold.name()};
}

}  // namespace

// ----- launch, stop, start --------------------------------------------------------

PM_TEST(launch_reports_running_state_ids_and_owned_handles) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    Process process(childSpec(holdArgs(ready, hold)), optionsWith(recorder, policy(RestartMode::Never)));
    PM_CHECK(ready.wait());

    PM_CHECK(process.status() == ProcessStatus::Running);
    PM_CHECK(process.ownsProcess());
    PM_CHECK(process.canControl());
    const std::optional<DWORD> processId = process.processId();
    PM_CHECK(processId.has_value());
    PM_CHECK(process.primaryThreadId().has_value());
    PM_CHECK(process.commandLine().find(hold.name()) != std::wstring::npos);

    const UniqueHandle handle = process.duplicateProcessHandle();
    PM_CHECK(handle.valid());
    PM_CHECK_EQ(::GetProcessId(handle.get()), *processId);
    const UniqueHandle thread = process.duplicatePrimaryThreadHandle();
    PM_CHECK(thread.valid());
    PM_CHECK_EQ(::GetThreadId(thread.get()), *process.primaryThreadId());

    PM_CHECK(recorder.waitFor(EventKind::Started));
    PM_CHECK_EQ(recorder.last(EventKind::Started)->processId, *processId);
    PM_CHECK_EQ(recorder.last(EventKind::Started)->restartAttempt, 0u);
}

PM_TEST(stop_terminates_without_restart_and_start_launches_again) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    Process process(childSpec(holdArgs(ready, hold)), optionsWith(recorder, policy(RestartMode::Always, 5)));
    PM_CHECK(ready.wait());
    const DWORD firstId = *process.processId();
    const UniqueHandle first = process.duplicateProcessHandle();

    PM_CHECK(process.stop());
    PM_CHECK(process.status() == ProcessStatus::Stopped);
    PM_CHECK(hasExited(first.get(), 0ms));  // stop() waits for termination to finish
    PM_CHECK(!process.processId().has_value());
    const std::optional<ExitInfo> exit = process.lastExit();
    PM_CHECK(exit.has_value());
    PM_CHECK(exit->requestedByStop);
    PM_CHECK_EQ(exit->exitCode, kStopExitCode);
    PM_CHECK_EQ(exit->processId, firstId);
    PM_CHECK(!process.stop());  // nothing left to stop

    PM_CHECK(process.start());
    PM_CHECK(!process.start());  // already running
    PM_CHECK(ready.wait());
    // `first` is still open, so its process ID cannot have been reused.
    PM_CHECK(*process.processId() != firstId);
    PM_CHECK(recorder.waitFor(EventKind::Started, 2));
    PM_CHECK(recorder.kinds() == (std::vector<EventKind>{EventKind::Started, EventKind::Stopped, EventKind::Started}));
    PM_CHECK_EQ(process.restartCount(), 0u);
}

PM_TEST(restart_method_replaces_the_running_process) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    Process process(childSpec(holdArgs(ready, hold)), optionsWith(recorder, policy(RestartMode::Never)));
    PM_CHECK(ready.wait());
    const UniqueHandle first = process.duplicateProcessHandle();
    const DWORD firstId = *process.processId();

    process.restart();
    PM_CHECK(hasExited(first.get(), 0ms));
    PM_CHECK(ready.wait());
    PM_CHECK(process.status() == ProcessStatus::Running);
    PM_CHECK(*process.processId() != firstId);
    PM_CHECK(recorder.waitFor(EventKind::Started, 2));
    PM_CHECK(recorder.kinds() == (std::vector<EventKind>{EventKind::Started, EventKind::Stopped, EventKind::Started}));
}

PM_TEST(invalid_executable_fails_with_win32_error) {
    TempDir temp;
    const std::filesystem::path missing = temp.path() / L"does-not-exist.exe";
    try {
        Process process(LaunchSpec::fromArguments(missing.wstring()));
        PM_FAIL("expected Win32Error");
    } catch (const Win32Error& error) {
        PM_CHECK(error.win32Error() == ERROR_FILE_NOT_FOUND || error.win32Error() == ERROR_PATH_NOT_FOUND);
    }
}

// ----- automatic restarts -----------------------------------------------------------

PM_TEST(unexpected_exit_restarts_with_the_same_command_line) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    Process process(childSpec(holdArgs(ready, hold)), optionsWith(recorder, policy(RestartMode::Always, 3)));
    PM_CHECK(ready.wait());
    const DWORD firstId = *process.processId();
    const UniqueHandle first = process.duplicateProcessHandle();

    hold.signal();  // the child exits on its own with code 0
    PM_CHECK(recorder.waitFor(EventKind::Started, 2));
    PM_CHECK(ready.wait());  // the new instance received the same arguments
    PM_CHECK(hasExited(first.get(), 0ms));

    const std::optional<ProcessEvent> exited = recorder.last(EventKind::Exited);
    PM_CHECK(exited.has_value() && exited->exit.has_value());
    PM_CHECK_EQ(exited->processId, firstId);
    PM_CHECK_EQ(exited->exit->exitCode, 0u);
    PM_CHECK(exited->exit->kind == ExitKind::Success);
    PM_CHECK(!exited->exit->requestedByStop);

    const std::optional<ProcessEvent> restarted = recorder.last(EventKind::Started);
    PM_CHECK_EQ(restarted->restartAttempt, 1u);
    PM_CHECK(restarted->processId != firstId);
    PM_CHECK(process.status() == ProcessStatus::Running);
    PM_CHECK_EQ(process.restartCount(), 1u);

    // Moving transfers ownership; destroying the new owner terminates the child.
    const UniqueHandle second = process.duplicateProcessHandle();
    {
        Process moved = std::move(process);
        PM_CHECK(moved.status() == ProcessStatus::Running);
    }
    PM_CHECK_THROWS(process.status(), std::logic_error);
    PM_CHECK(hasExited(second.get(), 0ms));
}

PM_TEST(on_failure_policy_does_not_restart_a_clean_exit) {
    EventRecorder recorder;
    Process process(childSpec({L"--exit-code", L"0"}), optionsWith(recorder, policy(RestartMode::OnFailure, 3)));
    PM_CHECK(recorder.waitFor(EventKind::Exited));
    PM_CHECK(process.status() == ProcessStatus::Stopped);
    PM_CHECK(process.lastExit()->kind == ExitKind::Success);
    PM_CHECK_EQ(recorder.count(EventKind::Started), 1u);
}

PM_TEST(retry_limit_ends_a_restart_loop) {
    EventRecorder recorder;
    Process process(childSpec({L"--exit-code", L"7"}), optionsWith(recorder, policy(RestartMode::OnFailure, 2)));
    PM_CHECK(recorder.waitFor(EventKind::GaveUp));
    PM_CHECK(process.status() == ProcessStatus::Failed);
    PM_CHECK(recorder.kinds() ==
             (std::vector<EventKind>{EventKind::Started, EventKind::Exited, EventKind::Started, EventKind::Exited,
                                     EventKind::Started, EventKind::Exited, EventKind::GaveUp}));
    PM_CHECK_EQ(process.restartCount(), 2u);
    PM_CHECK_EQ(process.lastExit()->exitCode, 7u);
    PM_CHECK(process.lastExit()->kind == ExitKind::Failure);
    PM_CHECK(!process.stop());

    // A manual start is still possible and gets a fresh retry budget.
    PM_CHECK(process.start());
    PM_CHECK(recorder.waitFor(EventKind::GaveUp, 2));
    PM_CHECK_EQ(recorder.count(EventKind::Started), 6u);
}

PM_TEST(restart_attempts_back_off) {
    EventRecorder recorder;
    Process process(childSpec({L"--exit-code", L"3"}),
                    optionsWith(recorder, policy(RestartMode::Always, 2, std::chrono::milliseconds(200))));
    PM_CHECK(recorder.waitFor(EventKind::GaveUp));
    // Only lower bounds, measured between consecutive Started callbacks. Started for a
    // process is delivered before the watchdog waits for that process, so before its
    // exit schedules the next attempt; the relaunch happens no earlier than the delay
    // after that. Both timestamps come from steady_clock, so the bound is exact.
    const auto firstGap = recorder.timeOf(EventKind::Started, 1) - recorder.timeOf(EventKind::Started, 0);
    const auto secondGap = recorder.timeOf(EventKind::Started, 2) - recorder.timeOf(EventKind::Started, 1);
    PM_CHECK(firstGap >= std::chrono::milliseconds(200));
    PM_CHECK(secondGap >= std::chrono::milliseconds(400));
}

PM_TEST(abnormal_termination_is_reported_as_such) {
    EventRecorder recorder;
    Process process(childSpec({L"--crash"}), optionsWith(recorder, policy(RestartMode::Never)));
    PM_CHECK(recorder.waitFor(EventKind::Exited));
    const std::optional<ProcessEvent> exited = recorder.last(EventKind::Exited);
    PM_CHECK_EQ(exited->exit->exitCode, static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION));
    PM_CHECK(exited->exit->kind == ExitKind::AbnormalTermination);
    PM_CHECK(process.status() == ProcessStatus::Stopped);
}

PM_TEST(failed_relaunches_are_reported_and_limited) {
    TempDir temp;
    const std::filesystem::path workDir = temp.path() / L"work";
    std::filesystem::create_directory(workDir);

    EventRecorder recorder;
    NamedEvent ready, hold;
    LaunchSpec spec = childSpec(holdArgs(ready, hold));
    spec.workingDirectory = workDir.wstring();
    Process process(spec, optionsWith(recorder, policy(RestartMode::Always, 2)));
    PM_CHECK(ready.wait());

    // Remove the working directory from the exit callback. Callbacks run on the
    // watchdog thread before it relaunches, so every relaunch deterministically fails.
    ProcessCallbacks callbacks = recorder.callbacks();
    callbacks.onExit = [&recorder, workDir](const ProcessEvent& event) {
        std::error_code ignored;
        for (int i = 0; i < 100 && std::filesystem::exists(workDir, ignored); ++i) {
            if (!std::filesystem::remove(workDir, ignored)) {
                ::Sleep(20);  // bounded retry while the exited child's handles are torn down
            }
        }
        recorder.add(event);
    };
    process.setCallbacks(callbacks);
    hold.signal();

    PM_CHECK(recorder.waitFor(EventKind::GaveUp));
    std::error_code ignored;
    PM_CHECK(!std::filesystem::exists(workDir, ignored));
    PM_CHECK_EQ(recorder.count(EventKind::RestartFailed), 2u);
    PM_CHECK(recorder.last(EventKind::RestartFailed)->errorCode != 0u);
    PM_CHECK(process.status() == ProcessStatus::Failed);
    PM_CHECK_EQ(process.restartCount(), 0u);

    // start() reports the same launch failure synchronously and keeps the status.
    PM_CHECK_THROWS(process.start(), Win32Error);
    PM_CHECK(process.status() == ProcessStatus::Failed);
}

PM_TEST(stop_cancels_a_pending_restart) {
    EventRecorder recorder;
    Process process(childSpec({L"--exit-code", L"1"}),
                    optionsWith(recorder, policy(RestartMode::Always, 3, std::chrono::seconds(60))));
    PM_CHECK(recorder.waitFor(EventKind::Exited));
    PM_CHECK(process.status() == ProcessStatus::Restarting);
    PM_CHECK(process.stop());
    PM_CHECK(process.status() == ProcessStatus::Stopped);
    PM_CHECK(recorder.waitFor(EventKind::Stopped));
    const std::optional<ProcessEvent> stopped = recorder.last(EventKind::Stopped);
    PM_CHECK_EQ(stopped->processId, 0u);
    PM_CHECK(!stopped->exit.has_value());
}

PM_TEST(destruction_during_a_pending_restart_is_prompt) {
    EventRecorder recorder;
    auto process =
        std::make_unique<Process>(childSpec({L"--exit-code", L"1"}),
                                  optionsWith(recorder, policy(RestartMode::Always, 3, std::chrono::seconds(60))));
    PM_CHECK(recorder.waitFor(EventKind::Exited));
    PM_CHECK(process->status() == ProcessStatus::Restarting);
    const auto before = std::chrono::steady_clock::now();
    process.reset();
    PM_CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(5));
    PM_CHECK_EQ(recorder.count(EventKind::Started), 1u);
}

// ----- Unicode and paths with spaces ---------------------------------------------------

PM_TEST(unicode_paths_and_arguments_round_trip) {
    TempDir temp(L"pm test Ünïcødé 测试");
    const std::filesystem::path childCopy = temp.path() / L"child copy ✓.exe";
    PM_CHECK(::CopyFileW(childExecutable().c_str(), childCopy.c_str(), FALSE));

    const std::vector<std::wstring> arguments = {
        L"--write-args",
        L"args.bin",  // relative: lands in the working directory
        L"plain",
        L"with space",
        L"",
        L"quote\"inside",
        L"trailing\\",
        L"back\\\\slash \\\"mix",
        L"Ünïcødé 测试 \U0001F600",
    };
    LaunchSpec spec = LaunchSpec::fromArguments(childCopy.wstring(), arguments);
    spec.workingDirectory = temp.path().wstring();

    EventRecorder recorder;
    {
        Process process(spec, optionsWith(recorder, policy(RestartMode::Never)));
        PM_CHECK(recorder.waitFor(EventKind::Exited));
        PM_CHECK_EQ(recorder.last(EventKind::Exited)->exit->exitCode, 0u);
    }

    std::ifstream in(temp.path() / L"args.bin", std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::vector<std::wstring> received;
    std::size_t start = 0;
    for (std::size_t end; (end = bytes.find('\0', start)) != std::string::npos; start = end + 1) {
        received.push_back(utf8ToWide(std::string_view(bytes).substr(start, end - start)));
    }
    PM_CHECK_EQ(received.size(), arguments.size());
    for (std::size_t i = 0; i < arguments.size() && i < received.size(); ++i) {
        PM_CHECK(received[i] == arguments[i]);
    }
}

// ----- attaching ----------------------------------------------------------------------

PM_TEST(attach_observes_reads_command_line_and_refuses_control) {
    EventRecorder ownerEvents, observerEvents;
    NamedEvent ready, hold;
    std::vector<std::wstring> arguments = holdArgs(ready, hold);
    arguments.push_back(L"argument with spaces");
    arguments.push_back(L"é测");
    Process owner(childSpec(arguments), optionsWith(ownerEvents, policy(RestartMode::Never)));
    PM_CHECK(ready.wait());
    const DWORD processId = *owner.processId();
    const UniqueHandle handle = owner.duplicateProcessHandle();

    {
        Process observer(AttachTo{processId}, optionsWith(observerEvents, policy(RestartMode::Always)));
        PM_CHECK(observer.status() == ProcessStatus::Running);
        PM_CHECK_EQ(*observer.processId(), processId);
        PM_CHECK(!observer.ownsProcess());
        PM_CHECK(!observer.canControl());
        PM_CHECK(!observer.primaryThreadId().has_value());
        PM_CHECK(observer.commandLine() == owner.commandLine());
        PM_CHECK_THROWS(observer.stop(), ControlNotPermittedError);
        PM_CHECK_THROWS(observer.suspend(), ControlNotPermittedError);
        PM_CHECK_THROWS(observer.restart(), ControlNotPermittedError);
        PM_CHECK_THROWS(observer.duplicateProcessHandle(PROCESS_TERMINATE), ControlNotPermittedError);
        PM_CHECK(observer.duplicateProcessHandle().valid());
    }
    // Destroying an observer never terminates the observed process.
    PM_CHECK(isAlive(handle.get()));

    Process observer(AttachTo{processId}, optionsWith(observerEvents, policy(RestartMode::Always)));
    hold.signal();
    PM_CHECK(observerEvents.waitFor(EventKind::Exited));
    PM_CHECK_EQ(observerEvents.last(EventKind::Exited)->exit->exitCode, 0u);
    PM_CHECK(observer.status() == ProcessStatus::Stopped);  // no relaunch without opt-in
    PM_CHECK_EQ(observerEvents.count(EventKind::Started), 0u);
}

PM_TEST(attach_with_restart_after_exit_relaunches_an_owned_copy) {
    EventRecorder ownerEvents, observerEvents;
    NamedEvent ready, hold;
    Process owner(childSpec(holdArgs(ready, hold)), optionsWith(ownerEvents, policy(RestartMode::Never)));
    PM_CHECK(ready.wait());

    AttachOptions attach;
    attach.restartAfterExit = true;
    Process observer(AttachTo{*owner.processId()}, optionsWith(observerEvents, policy(RestartMode::Always, 1)), attach);
    hold.signal();
    PM_CHECK(observerEvents.waitFor(EventKind::Started));
    PM_CHECK(ready.wait());  // relaunched from the extracted command line
    PM_CHECK(observer.status() == ProcessStatus::Running);
    PM_CHECK(observer.ownsProcess());
    PM_CHECK(observer.canControl());
    PM_CHECK(ownerEvents.waitFor(EventKind::Exited));
    PM_CHECK(owner.status() == ProcessStatus::Stopped);

    const UniqueHandle relaunched = observer.duplicateProcessHandle();
    PM_CHECK(observer.stop());
    PM_CHECK(hasExited(relaunched.get(), 0ms));
}

// ----- suspension ------------------------------------------------------------------------

PM_TEST(suspend_and_resume_change_every_thread_suspend_count) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    std::vector<std::wstring> arguments = holdArgs(ready, hold);
    arguments.insert(arguments.begin(), {L"--threads", L"3"});
    Process process(childSpec(arguments), optionsWith(recorder, policy(RestartMode::Never)));
    PM_CHECK(ready.wait());
    const DWORD processId = *process.processId();

    PM_CHECK(process.suspend());
    PM_CHECK(process.status() == ProcessStatus::Suspended);
    PM_CHECK(!process.suspend());
    std::vector<DWORD> counts = probeSuspendCounts(processId);
    PM_CHECK(counts.size() >= 4u);  // main thread + 3 helpers (+ any loader/pool threads)
    for (DWORD count : counts) {
        PM_CHECK(count >= 1u);
    }

    PM_CHECK(process.resume());
    PM_CHECK(!process.resume());
    PM_CHECK(process.status() == ProcessStatus::Running);
    counts = probeSuspendCounts(processId);
    PM_CHECK(counts.size() >= 4u);
    for (DWORD count : counts) {
        PM_CHECK_EQ(count, 0u);
    }

    hold.signal();  // the resumed child still works and exits normally
    PM_CHECK(recorder.waitFor(EventKind::Exited));
    PM_CHECK(recorder.kinds() ==
             (std::vector<EventKind>{EventKind::Started, EventKind::Suspended, EventKind::Resumed, EventKind::Exited}));
}

PM_TEST(stop_works_while_suspended) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    Process process(childSpec(holdArgs(ready, hold)), optionsWith(recorder, policy(RestartMode::Always)));
    PM_CHECK(ready.wait());
    const UniqueHandle handle = process.duplicateProcessHandle();
    PM_CHECK(process.suspend());
    PM_CHECK(process.stop());
    PM_CHECK(hasExited(handle.get(), 0ms));
    PM_CHECK(process.status() == ProcessStatus::Stopped);
}

PM_TEST(destroying_a_controlling_observer_resumes_the_borrowed_process) {
    EventRecorder ownerEvents, observerEvents;
    NamedEvent ready, hold;
    Process owner(childSpec(holdArgs(ready, hold)), optionsWith(ownerEvents, policy(RestartMode::Never)));
    PM_CHECK(ready.wait());
    const DWORD processId = *owner.processId();
    const UniqueHandle handle = owner.duplicateProcessHandle();
    {
        AttachOptions attach;
        attach.allowControl = true;
        Process observer(AttachTo{processId}, optionsWith(observerEvents, policy(RestartMode::Never)), attach);
        PM_CHECK(observer.canControl());
        PM_CHECK(observer.suspend());
        const std::vector<DWORD> counts = probeSuspendCounts(processId);
        PM_CHECK(!counts.empty());
        for (DWORD count : counts) {
            PM_CHECK(count >= 1u);
        }
    }
    PM_CHECK(isAlive(handle.get()));
    const std::vector<DWORD> counts = probeSuspendCounts(processId);
    PM_CHECK(!counts.empty());
    for (DWORD count : counts) {
        PM_CHECK_EQ(count, 0u);
    }
}

// ----- destruction -------------------------------------------------------------------------

PM_TEST(destruction_terminates_owned_children_unless_disabled) {
    NamedEvent ready, hold;
    UniqueHandle terminated;
    {
        Process process(childSpec(holdArgs(ready, hold)));
        PM_CHECK(ready.wait());
        terminated = process.duplicateProcessHandle();
    }
    PM_CHECK(hasExited(terminated.get(), 0ms));

    std::optional<TerminateOnExit> survivor;
    {
        ProcessOptions options;
        options.terminateOnDestruction = false;
        Process process(childSpec(holdArgs(ready, hold)), options);
        // Take the cleanup handle first, so a failed check below cannot leak the child.
        survivor.emplace(process.duplicateProcessHandle(SYNCHRONIZE | PROCESS_TERMINATE));
        PM_CHECK(ready.wait());
    }
    PM_CHECK(isAlive(survivor->get()));
}

// ----- callbacks -----------------------------------------------------------------------------

PM_TEST(callbacks_run_serially_on_one_watchdog_thread) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    Process process(childSpec(holdArgs(ready, hold)), optionsWith(recorder, policy(RestartMode::Never)));
    PM_CHECK(ready.wait());
    PM_CHECK(process.suspend());
    PM_CHECK(process.resume());
    PM_CHECK(process.stop());
    PM_CHECK(process.start());
    PM_CHECK(process.stop());
    PM_CHECK(recorder.waitFor(EventKind::Stopped, 2));

    PM_CHECK(recorder.kinds() == (std::vector<EventKind>{EventKind::Started, EventKind::Suspended, EventKind::Resumed,
                                                         EventKind::Stopped, EventKind::Started, EventKind::Stopped}));
    const std::vector<std::thread::id> threads = recorder.threads();
    for (const std::thread::id& id : threads) {
        PM_CHECK(id == threads.front());
    }
    PM_CHECK(threads.front() != std::this_thread::get_id());
}

PM_TEST(callbacks_may_call_back_into_the_same_process) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    std::atomic<int> statusDuringExit{-1};
    std::atomic<bool> startedFromCallback{false};
    Process process(childSpec(holdArgs(ready, hold)),
                    optionsWith(recorder, policy(RestartMode::Always, 3, std::chrono::seconds(60))));
    PM_CHECK(ready.wait());

    ProcessCallbacks callbacks = recorder.callbacks();
    callbacks.onExit = [&](const ProcessEvent& event) {
        recorder.add(event);
        statusDuringExit = static_cast<int>(process.status());
        process.stop();  // cancels the pending restart from inside a callback
    };
    callbacks.onStop = [&](const ProcessEvent& event) {
        recorder.add(event);
        if (!startedFromCallback.exchange(true)) {
            process.start();  // and launches again, still from the watchdog thread
        }
    };
    process.setCallbacks(callbacks);

    hold.signal();
    PM_CHECK(recorder.waitFor(EventKind::Started, 2));
    PM_CHECK(ready.wait());
    PM_CHECK_EQ(statusDuringExit.load(), static_cast<int>(ProcessStatus::Restarting));
    PM_CHECK(recorder.kinds() ==
             (std::vector<EventKind>{EventKind::Started, EventKind::Exited, EventKind::Stopped, EventKind::Started}));
    PM_CHECK(process.status() == ProcessStatus::Running);
    PM_CHECK_EQ(process.restartCount(), 0u);
}

PM_TEST(callback_for_the_initial_launch_may_use_the_process) {
    // A class member whose onStart refers back to it. The watchdog only starts once the
    // constructor has stored its state, so even the first callback may use the object.
    struct Supervisor {
        std::promise<std::optional<DWORD>> seenByCallback;
        Process process;

        Supervisor(LaunchSpec spec, RestartPolicy restart)
            : process(std::move(spec), [this, restart] {
                  ProcessOptions options;
                  options.restart = restart;
                  options.callbacks.onStart = [this](const ProcessEvent&) {
                      seenByCallback.set_value(process.processId());
                  };
                  return options;
              }()) {}
    };
    NamedEvent ready, hold;
    Supervisor supervisor(childSpec(holdArgs(ready, hold)), policy(RestartMode::Never));
    std::future<std::optional<DWORD>> seen = supervisor.seenByCallback.get_future();
    PM_CHECK(seen.wait_for(kWait) == std::future_status::ready);
    const std::optional<DWORD> processId = seen.get();
    PM_CHECK(processId.has_value());
    PM_CHECK(processId == supervisor.process.processId());
    PM_CHECK(ready.wait());
}

PM_TEST(callback_exceptions_are_contained_and_logged) {
    auto logger = std::make_shared<MemoryLogger>();
    EventRecorder recorder;
    NamedEvent ready, hold;
    ProcessOptions options = optionsWith(recorder, policy(RestartMode::Never));
    options.logger = logger;
    options.callbacks.onStart = [&recorder](const ProcessEvent& event) {
        recorder.add(event);
        throw std::runtime_error("boom from onStart");
    };
    Process process(childSpec(holdArgs(ready, hold)), options);
    PM_CHECK(ready.wait());
    PM_CHECK(recorder.waitFor(EventKind::Started));
    PM_CHECK(process.stop());
    PM_CHECK(recorder.waitFor(EventKind::Stopped));  // later events are still delivered
    PM_CHECK(logger->contains(LogLevel::Error, L"boom from onStart"));
}

// ----- logging -----------------------------------------------------------------------------

PM_TEST(logger_failures_do_not_affect_process_management) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    ProcessOptions options = optionsWith(recorder, policy(RestartMode::Never));
    options.logger = std::make_shared<ThrowingLogger>();
    Process process(childSpec(holdArgs(ready, hold)), options);
    PM_CHECK(ready.wait());
    PM_CHECK(process.suspend());
    PM_CHECK(process.resume());
    PM_CHECK(process.stop());
    PM_CHECK(process.start());
    PM_CHECK(recorder.waitFor(EventKind::Started, 2));
}

PM_TEST(logger_may_take_a_lock_held_by_callers_of_the_process) {
    // Process never calls the logger while it holds an internal lock. A logger that
    // takes an application lock therefore cannot deadlock with a thread that holds
    // that lock while it queries the Process. Smoke test: the restart loop below logs
    // on the watchdog thread while this thread keeps taking the same lock.
    class LockingLogger final : public Logger {
    public:
        explicit LockingLogger(std::mutex& applicationLock) : applicationLock_(applicationLock) {}
        void write(LogLevel, std::wstring_view, std::wstring_view) override {
            std::lock_guard<std::mutex> lock(applicationLock_);
            ++lines;
        }
        std::atomic<int> lines{0};

    private:
        std::mutex& applicationLock_;
    };

    std::mutex applicationLock;
    auto logger = std::make_shared<LockingLogger>(applicationLock);
    EventRecorder recorder;
    ProcessOptions options = optionsWith(recorder, policy(RestartMode::OnFailure, 5));
    options.logger = logger;
    Process process(childSpec({L"--exit-code", L"5"}), options);
    const auto deadline = std::chrono::steady_clock::now() + kWait;
    while (!recorder.waitFor(EventKind::GaveUp, 1, 0ms) && std::chrono::steady_clock::now() < deadline) {
        std::lock_guard<std::mutex> lock(applicationLock);
        (void)process.status();
        (void)process.lastExit();
    }
    PM_CHECK(recorder.waitFor(EventKind::GaveUp));
    PM_CHECK(logger->lines.load() > 0);
}

PM_TEST(logs_omit_arguments_unless_enabled) {
    for (const bool logCommandLine : {false, true}) {
        auto logger = std::make_shared<MemoryLogger>();
        NamedEvent ready, hold;
        std::vector<std::wstring> arguments = holdArgs(ready, hold);
        arguments.push_back(L"--token=s3cr3t");
        ProcessOptions options;
        options.logger = logger;
        options.logCommandLine = logCommandLine;
        options.restart = policy(RestartMode::Never);
        Process process(childSpec(arguments), options);
        PM_CHECK(ready.wait());
        PM_CHECK(process.stop());
        PM_CHECK(logger->contains(LogLevel::Info, L"launched process"));
        PM_CHECK(logger->contains(LogLevel::Info, L"stopped by request"));
        PM_CHECK_EQ(logger->contains(L"s3cr3t"), logCommandLine);
    }
}

PM_TEST(file_logger_records_a_lifecycle) {
    TempDir temp;
    const std::filesystem::path logPath = temp.path() / L"lifecycle.log";
    {
        auto logger = std::make_shared<FileLogger>(logPath);
        EventRecorder recorder;
        NamedEvent ready, hold;
        ProcessOptions options = optionsWith(recorder, policy(RestartMode::Always, 1));
        options.logger = logger;
        Process process(childSpec(holdArgs(ready, hold)), options);
        PM_CHECK(ready.wait());
        hold.signal();
        PM_CHECK(recorder.waitFor(EventKind::Started, 2));
        PM_CHECK(process.stop());
        PM_CHECK_EQ(logger->failedWrites(), 0u);
    }
    std::ifstream in(logPath, std::ios::binary);
    const std::string log((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    PM_CHECK(log.find("[INFO] [test] launched process") != std::string::npos);
    PM_CHECK(log.find("exited with code 0x00000000 (success)") != std::string::npos);
    PM_CHECK(log.find("restart attempt 1: launched process") != std::string::npos);
    PM_CHECK(log.find("stopped by request") != std::string::npos);
    PM_CHECK(log.find("Process object destroyed") != std::string::npos);
}

// ----- concurrency smoke test ----------------------------------------------------------------

PM_TEST(concurrent_calls_from_several_threads_stay_consistent) {
    EventRecorder recorder;
    NamedEvent ready, hold;
    Process process(childSpec(holdArgs(ready, hold)), optionsWith(recorder, policy(RestartMode::Never)));
    PM_CHECK(ready.wait());

    std::atomic<bool> running{true};
    std::atomic<int> unexpectedErrors{0};
    std::vector<std::thread> threads;
    // A failed check throws; stop and join the workers first, otherwise destroying
    // joinable std::thread objects would terminate the whole test run.
    struct JoinOnExit {
        std::atomic<bool>& running;
        std::vector<std::thread>& threads;
        ~JoinOnExit() {
            running = false;
            for (std::thread& thread : threads) {
                if (thread.joinable()) {
                    thread.join();
                }
            }
        }
    } joinOnExit{running, threads};
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            while (running) {
                try {
                    (void)process.status();
                    (void)process.processId();
                    (void)process.duplicateProcessHandle();
                    if (process.suspend()) {
                        process.resume();
                    }
                } catch (...) {
                    ++unexpectedErrors;
                }
            }
        });
    }
    for (int i = 0; i < 5; ++i) {
        PM_CHECK(process.stop());
        PM_CHECK(process.start());
    }
    running = false;
    for (std::thread& thread : threads) {
        thread.join();
    }
    PM_CHECK_EQ(unexpectedErrors.load(), 0);
    PM_CHECK(process.status() == ProcessStatus::Running || process.status() == ProcessStatus::Suspended);
    PM_CHECK(process.stop());
    PM_CHECK(process.status() == ProcessStatus::Stopped);
}

int main(int argc, char** argv) {
    try {
        (void)childExecutable();  // fail early with a clear message if --child is missing
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 2;
    }
    return pmtest::run(argc, argv);
}
