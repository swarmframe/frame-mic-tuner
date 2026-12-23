// 外部コマンドの実行の実装。
#include "command.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace {

/**
 * 単調増加の時計で今の時刻を ms で返す。
 * @return ms
 */
long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

/**
 * パイプから読めるだけ読んで足す。
 * @param fd 読むパイプ（非ブロッキング）
 * @param text 追加先
 * @return まだ開いている（EOF でない）なら true
 */
bool drain(int fd, std::string& text, std::size_t limit, bool& truncated) {
    char buffer[4096];
    // Give the other pipe and the deadline a turn even during continuous output.
    for (int reads = 0; reads < 16; ++reads) {
        const ssize_t n = ::read(fd, buffer, sizeof(buffer));
        if (n > 0) {
            const auto count = static_cast<std::size_t>(n);
            const auto captured = std::min(count, limit - text.size());
            text.append(buffer, captured);
            truncated |= captured < count;
            continue;
        }
        if (n == 0) return false;
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK;
    }
    return true;
}

/**
 * パイプの両端を閉じる（開いているものだけ）。
 * @param fds パイプ
 */
void closePipe(int fds[2]) {
    for (int i = 0; i < 2; ++i) {
        if (fds[i] >= 0) ::close(fds[i]);
        fds[i] = -1;
    }
}

}  // namespace

std::string audioPreferencesHelper() {
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] != '/') return {};
    const std::string path = std::string(home) + "/.local/bin/frame-mic-tuner-uninstall";
    return ::access(path.c_str(), X_OK) == 0 ? path : std::string();
}

CommandResult runCommand(const std::vector<std::string>& argv, int timeoutMs, std::size_t stdoutLimit) {
    CommandResult result;
    if (argv.empty()) return result;
    const long long started = nowMs();

    // exec に渡す配列は fork の前に作っておく（子プロセスではメモリを確保しない）
    std::vector<char*> args;
    for (const auto& arg : argv) args.push_back(const_cast<char*>(arg.c_str()));
    args.push_back(nullptr);

    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (::pipe2(outPipe, O_CLOEXEC) != 0 || ::pipe2(errPipe, O_CLOEXEC) != 0) {
        result.err = std::string("pipe: ") + std::strerror(errno);
        closePipe(outPipe);
        closePipe(errPipe);
        return result;
    }
    if (::fcntl(outPipe[0], F_SETFL, O_NONBLOCK) < 0 ||
        ::fcntl(errPipe[0], F_SETFL, O_NONBLOCK) < 0) {
        result.err = std::string("fcntl: ") + std::strerror(errno);
        closePipe(outPipe);
        closePipe(errPipe);
        return result;
    }
    const int devNull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);

    const pid_t pid = ::fork();
    if (pid < 0) {
        result.err = std::string("fork: ") + std::strerror(errno);
        closePipe(outPipe);
        closePipe(errPipe);
        if (devNull >= 0) ::close(devNull);
        return result;
    }
    if (pid == 0) {
        // 子プロセス: ここでは async-signal-safe な呼び出しだけを使う
        if (devNull >= 0) ::dup2(devNull, STDIN_FILENO);
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(errPipe[1], STDERR_FILENO);
        // 呼び出したスレッドがシグナルを止めていても、子プロセスには持ち越さない
        sigset_t empty;
        sigemptyset(&empty);
        ::sigprocmask(SIG_SETMASK, &empty, nullptr);
        ::execvp(args[0], args.data());
        ::_exit(127);  // exec できなかった
    }

    // 親プロセス: 書き込み側を閉じて、両方の出力を時間切れまで読む
    ::close(outPipe[1]);
    ::close(errPipe[1]);
    outPipe[1] = -1;
    errPipe[1] = -1;
    if (devNull >= 0) ::close(devNull);
    const long long deadline = nowMs() + timeoutMs;
    bool outOpen = true;
    bool errOpen = true;
    bool outTruncated = false;
    bool errTruncated = false;
    bool timedOut = false;
    int status = 0;
    bool childExited = false;
    int waitError = 0;
    int pollError = 0;
    while (outOpen || errOpen || !childExited) {
        const long long left = deadline - nowMs();
        if (left <= 0) {
            timedOut = true;
            break;
        }
        if (!childExited) {
            const pid_t waited = ::waitpid(pid, &status, WNOHANG);
            if (waited < 0) {
                if (errno == EINTR) continue;
                waitError = errno;
                break;
            }
            childExited = waited == pid;
        }
        if (!outOpen && !errOpen && childExited) break;

        pollfd fds[2] = {{outPipe[0], POLLIN, 0}, {errPipe[0], POLLIN, 0}};
        if (!outOpen) fds[0].fd = -1;  // 閉じたほうは poll で見ない
        if (!errOpen) fds[1].fd = -1;
        // EOF does not imply that the child exited. With no pipes left,
        // periodically reap it without waiting past the original deadline.
        const int waitMs = static_cast<int>(outOpen || errOpen ? left : std::min(left, 2LL));
        const int ready = ::poll(fds, 2, waitMs);
        if (ready < 0) {
            if (errno == EINTR) continue;
            pollError = errno;
            break;
        }
        if (outOpen && fds[0].revents != 0) outOpen = drain(outPipe[0], result.out, stdoutLimit, outTruncated);
        if (errOpen && fds[1].revents != 0) errOpen = drain(errPipe[0], result.err, 1024 * 1024, errTruncated);
    }
    closePipe(outPipe);
    closePipe(errPipe);
    if ((timedOut || pollError != 0) && !childExited) {
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    if (waitError != 0 || pollError != 0) {
        result.status = CommandResult::Status::MonitorFailed;
        const char* operation = waitError != 0 ? "waitpid: " : "poll: ";
        result.err.insert(0, std::string(operation) + std::strerror(waitError != 0 ? waitError : pollError) + "\n");
    } else if (timedOut) {
        result.status = CommandResult::Status::Timeout;
    } else if (WIFEXITED(status)) {
        result.exitCode = WEXITSTATUS(status);
        result.status = result.exitCode != 0 ? CommandResult::Status::Failed
                     : outTruncated ? CommandResult::Status::OutputLimit : CommandResult::Status::Ok;
        if (result.exitCode == 127 && !outTruncated && result.out.empty() && result.err.empty()) {
            result.status = CommandResult::Status::SpawnFailed;
            result.err = "コマンドが見つかりません";
        }
    } else {
        result.status = CommandResult::Status::Failed;
        if (WIFSIGNALED(status)) result.termSignal = WTERMSIG(status);
    }
    if (errTruncated) result.err += "\n[stderr truncated]";
    result.elapsedMs = nowMs() - started;
    return result;
}

std::string describeCommand(const std::vector<std::string>& argv, const CommandResult& result) {
    std::string line;
    for (const auto& arg : argv) line += (line.empty() ? "" : " ") + arg;
    switch (result.status) {
        case CommandResult::Status::Ok: line += " -> 成功"; break;
        case CommandResult::Status::Failed:
            if (result.exitCode >= 0) {
                line += " -> 終了コード " + std::to_string(result.exitCode);
            } else if (result.termSignal != 0) {
                line += " -> シグナル " + std::to_string(result.termSignal) + " で終了";
            } else {
                line += " -> 終了状態を取得できません";
            }
            break;
        case CommandResult::Status::Timeout: line += " -> 時間切れで止めました"; break;
        case CommandResult::Status::SpawnFailed: line += " -> 起動できません"; break;
        case CommandResult::Status::MonitorFailed: line += " -> 子プロセスの監視に失敗"; break;
        case CommandResult::Status::OutputLimit: line += " -> stdout exceeded capture limit"; break;
    }
    line += " (" + std::to_string(result.elapsedMs) + " ms)";
    std::string err = result.err;
    while (!err.empty() && (err.back() == '\n' || err.back() == ' ')) err.pop_back();
    const size_t newline = err.find('\n');
    if (newline != std::string::npos) err = err.substr(0, newline);  // 1 行目だけ
    if (!err.empty()) line += ": " + err;
    return line;
}
