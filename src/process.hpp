// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace ngmcp {

struct ProcessResult {
    bool started = false;     // false: fork/exec failed, see error
    std::string error;
    int exit_code = -1;       // valid when exited
    bool exited = false;
    int signal = 0;           // terminating signal, if any
    bool timed_out = false;
    bool cancelled = false;   // request_stop() was called: the process was killed
    std::string output;       // stdout and stderr, interleaved
    bool output_truncated = false;
};

// Runs argv[0] (looked up in PATH) in cwd with stdin from /dev/null, collecting stdout
// and stderr up to max_output bytes. The child gets its own process group: on timeout the
// whole group is killed. DISPLAY is removed from its environment, so that ngspice never
// opens plot windows on the server.
ProcessResult run_process(const std::vector<std::string>& argv,
                          const std::filesystem::path& cwd,
                          int timeout_ms,
                          std::size_t max_output);

// Closing (SIGINT, SIGTERM, SIGHUP). Both may be called from a signal handler. request_stop() kills
// the process run_process() is waiting for, if any, and makes run_process() return at once (with
// `cancelled` set); the program then leaves its main loop and removes its temporary directories.
void request_stop() noexcept;
bool stop_requested() noexcept;

// A private directory under $TMPDIR (or /tmp), removed by the destructor.
class TempDir {
public:
    TempDir();
    ~TempDir();
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace ngmcp
