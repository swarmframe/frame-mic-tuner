#include "command.h"

#include <chrono>
#include <cstdio>
#include <signal.h>

int main() {
    const auto start = std::chrono::steady_clock::now();
    const auto timeout = runCommand({"/bin/sh", "-c", "exec >/dev/null 2>&1; exec sleep 2"}, 50);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    if (timeout.status != CommandResult::Status::Timeout || elapsed >= std::chrono::seconds(1)) {
        std::fprintf(stderr, "Child closed both pipes and exceeded its deadline\n");
        return 1;
    }

    const auto result = runCommand({"/bin/sh", "-c", "printf output; printf error >&2; exit 7"});
    if (result.status != CommandResult::Status::Failed || result.exitCode != 7 ||
        result.out != "output" || result.err != "error") {
        std::fprintf(stderr, "Polling did not preserve the child's output and exit status\n");
        return 1;
    }

    const std::vector<std::string> signaledCommand = {"/bin/sh", "-c", "kill -TERM $$"};
    const auto signaled = runCommand(signaledCommand);
    if (signaled.status != CommandResult::Status::Failed || signaled.termSignal != SIGTERM ||
        describeCommand(signaledCommand, signaled).find(std::to_string(SIGTERM)) == std::string::npos) {
        std::fprintf(stderr, "The term signal must survive waitpid and appear in the diagnostic\n");
        return 1;
    }

    const auto previousHandler = ::signal(SIGCHLD, SIG_IGN);
    const std::vector<std::string> ignoredCommand = {"/bin/sh", "-c", "exit 0"};
    const auto unobserved = runCommand(ignoredCommand);
    ::signal(SIGCHLD, previousHandler);
    if (unobserved.status != CommandResult::Status::MonitorFailed || unobserved.termSignal != 0 ||
        describeCommand(ignoredCommand, unobserved).find("waitpid") == std::string::npos) {
        std::fprintf(stderr, "A waitpid error must be distinguishable from termination by signal\n");
        return 1;
    }

    const std::vector<std::string> command = {"/bin/sh", "-c", "head -c 1048577 /dev/zero"};
    const auto limited = runCommand(command);
    const auto full = runCommand(command, 2000, kPipeWireGraphOutputLimit);
    if (limited.status != CommandResult::Status::OutputLimit || limited.out.size() != 1048576 ||
        !full.ok() || full.out.size() != 1048577) {
        std::fprintf(stderr, "Large stdout must be captured in full or reported as truncated\n");
        return 1;
    }
}
