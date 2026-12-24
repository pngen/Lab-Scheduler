// Documented contracts of the command line programs, run as real processes.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <string>
#include <thread>
#include <vector>

#include "lab_scheduler/cluster.hpp"
#include "test_framework.hpp"

using namespace lab_scheduler;

namespace {

/// Runs a program to its end and returns its exit code. The program ends with
/// the test process if that ends first.
int run(const std::string& executable, const std::vector<std::string>& arguments) {
    static const HANDLE job = []() {
        const HANDLE created = CreateJobObjectA(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        static_cast<void>(
            SetInformationJobObject(created, JobObjectExtendedLimitInformation, &limits, sizeof(limits)));
        return created;
    }();
    std::string command = "\"" + executable + "\"";
    std::replace(command.begin(), command.end(), '/', '\\');
    for (const std::string& argument : arguments) {
        command += " \"" + argument + "\"";
    }
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                       nullptr, &startup, &process) == FALSE) {
        return -1;
    }
    static_cast<void>(AssignProcessToJobObject(job, process.hProcess));
    static_cast<void>(ResumeThread(process.hThread));
    static_cast<void>(WaitForSingleObject(process.hProcess, INFINITE));
    DWORD code = 0;
    static_cast<void>(GetExitCodeProcess(process.hProcess, &code));
    static_cast<void>(CloseHandle(process.hThread));
    static_cast<void>(CloseHandle(process.hProcess));
    return static_cast<int>(code);
}

}  // namespace

LS_TEST(contract_a_port_out_of_range_is_refused) {
    LS_CHECK_EQ(run(LAB_SCHEDULER_COORDINATOR_EXE, {"--port", "70000"}), 2);
}

LS_TEST(contract_a_missing_option_value_is_refused) {
    // Without this the coordinator would run and keep nothing.
    LS_CHECK_EQ(run(LAB_SCHEDULER_COORDINATOR_EXE, {"--port", "0", "--state"}), 2);
}

LS_TEST(contract_an_unknown_option_is_refused) {
    LS_CHECK_EQ(run(LAB_SCHEDULER_COORDINATOR_EXE, {"--port", "0", "--sate", "state.lss"}), 2);
}

LS_TEST(contract_a_failed_inspection_fails_the_program) {
    CoordinatorServer server;
    const Result<CoordinatorStatus> status = server.start(CoordinatorConfig{});
    LS_CHECK(status.ok());
    if (!status.ok()) {
        return;
    }
    std::thread serving([&server]() { static_cast<void>(server.run()); });
    const std::string port = std::to_string(status.value().port);
    LS_CHECK_EQ(run(LAB_SCHEDULER_CLI_EXE, {"--port", port, "epoch"}), 0);
    LS_CHECK_EQ(run(LAB_SCHEDULER_CLI_EXE, {"--port", port, "placement", "plc-0000000000000001"}), 1);
    server.request_shutdown();
    serving.join();
}
#endif  // _WIN32
