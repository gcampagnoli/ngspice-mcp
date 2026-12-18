// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace ngmcp {

// What a netlist may reach on the host. Netlists come from MCP clients, possibly remote
// ones through mcp-proxy-server, and ngspice can read and write files and run shell commands
// from its .control blocks: unless unsafe is set, check_netlist refuses
//  - control commands that run programs or load code (shell, codemodel, osdi, edit, ...),
//    and "set unixcom", which turns unknown commands into shell commands;
//  - paths (any token starting with / or ~, or containing a .. component) that resolve
//    outside the netlist's own directory and the allowed directories.
// It is a filter, not a sandbox: run the server under an unprivileged account.
struct PathPolicy {
    bool unsafe = false;
    std::vector<std::filesystem::path> allowed_dirs; // canonical
};

// Returns an empty string when the text is acceptable, the reason otherwise.
// base_dir: the directory relative paths resolve against (where ngspice runs).
// outputs, if given, receives the files the control commands write (write, wrdata,
// redirections, ...), as absolute paths; it is filled with --allow-unsafe too.
std::string check_netlist(const std::string& text,
                          const PathPolicy& policy,
                          const std::filesystem::path& base_dir,
                          std::vector<std::filesystem::path>* outputs = nullptr);

// True when the netlist has a .control (or .exec) block: ngspice then runs the analyses
// that block asks for, instead of the dot analyses.
bool has_control_block(const std::string& text);

// True if path (made canonical) lies inside dir (already canonical).
bool path_within(const std::filesystem::path& path, const std::filesystem::path& dir);

struct LogValue {
    std::string name;
    double value;
    std::string extra; // e.g. "targ= ... trig= ..." or "at= ..."
};

struct LogSummary {
    std::vector<LogValue> values;     // .meas results and "name = value" lines
    std::vector<std::string> errors;  // lines with "error"
    std::vector<std::string> warnings;
};

LogSummary summarize_log(const std::string& log);

} // namespace ngmcp
