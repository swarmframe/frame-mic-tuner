#include "command.h"

#include <chrono>
#include <cstdio>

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
}
