// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "process.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ngmcp {

namespace {
std::atomic<bool> g_stop{false};
std::atomic<pid_t> g_child{0};  // the process being waited for
}  // namespace

void request_stop() noexcept {
    g_stop = true;
    const pid_t pid = g_child.load();
    if (pid > 0) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
    }
}

bool stop_requested() noexcept { return g_stop.load(); }

ProcessResult run_process(const std::vector<std::string>& argv,
                          const std::filesystem::path& cwd,
                          int timeout_ms,
                          std::size_t max_output) {
    ProcessResult r;
    if (argv.empty()) {
        r.error = "empty command";
        return r;
    }
    if (stop_requested()) {
        r.error = "the server is closing";
        r.cancelled = true;
        return r;
    }

    int out[2];
    if (pipe(out) != 0) {
        r.error = std::string("pipe: ") + std::strerror(errno);
        return r;
    }
    // Reports an exec failure to the parent: the pipe closes on a successful exec.
    int status_pipe[2];
    if (pipe(status_pipe) != 0) {
        r.error = std::string("pipe: ") + std::strerror(errno);
        close(out[0]);
        close(out[1]);
        return r;
    }
    fcntl(status_pipe[1], F_SETFD, FD_CLOEXEC);

    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    const std::string dir = cwd.string();

    const pid_t pid = fork();
    if (pid < 0) {
        r.error = std::string("fork: ") + std::strerror(errno);
        close(out[0]);
        close(out[1]);
        close(status_pipe[0]);
        close(status_pipe[1]);
        return r;
    }
    if (pid == 0) {
        setpgid(0, 0);
        close(out[0]);
        close(status_pipe[0]);
        const int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        dup2(out[1], STDOUT_FILENO);
        dup2(out[1], STDERR_FILENO);
        close(out[1]);
        unsetenv("DISPLAY");
        int err = 0;
        if (chdir(dir.c_str()) != 0) {
            err = errno;
        } else {
            execvp(args[0], args.data());
            err = errno;
        }
        ssize_t ignored = write(status_pipe[1], &err, sizeof err);
        (void)ignored;
        _exit(127);
    }

    setpgid(pid, pid); // also from the parent, to win the race with kill()
    g_child = pid;
    close(out[1]);
    close(status_pipe[1]);

    int child_errno = 0;
    ssize_t n;
    do {
        n = read(status_pipe[0], &child_errno, sizeof child_errno);
    } while (n < 0 && errno == EINTR);
    close(status_pipe[0]);
    if (n == static_cast<ssize_t>(sizeof child_errno)) {
        close(out[0]);
        waitpid(pid, nullptr, 0);
        r.error = "cannot run " + argv[0] + ": " + std::strerror(child_errno);
        return r;
    }
    r.started = true;

    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[65536];
    for (;;) {
        if (stop_requested()) {
            r.cancelled = true;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            break;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
        if (left <= 0) {
            r.timed_out = true;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            break;
        }
        pollfd pfd{out[0], POLLIN, 0};
        const int pr = poll(&pfd, 1, static_cast<int>(left > 1000 ? 1000 : left));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        n = read(out[0], buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break; // every writer closed the pipe
        const std::size_t room = r.output.size() < max_output ? max_output - r.output.size() : 0;
        if (static_cast<std::size_t>(n) > room) r.output_truncated = true;
        r.output.append(buf, static_cast<std::size_t>(n) < room ? static_cast<std::size_t>(n) : room);
    }
    close(out[0]);

    // From here on this thread alone kills it: the process id stays ours until it is reaped below, so a
    // signal handler could never hit a stranger.
    g_child = 0;
    int status = 0;
    for (;;) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0 && errno != EINTR) break;
        if (stop_requested()) {
            r.cancelled = true;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            break;
        }
        usleep(5000);
    }
    // Leftover processes of the group (if ngspice spawned any).
    kill(-pid, SIGKILL);
    if (WIFEXITED(status)) {
        r.exited = true;
        r.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        r.signal = WTERMSIG(status);
    }
    return r;
}

TempDir::TempDir() {
    const char* base = std::getenv("TMPDIR");
    std::string tmpl = std::string(base && *base ? base : "/tmp") + "/ngspice-mcp.XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (!mkdtemp(buf.data()))
        throw std::system_error(errno, std::generic_category(), "mkdtemp " + tmpl);
    path_ = buf.data();
}

TempDir::~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
}

} // namespace ngmcp
