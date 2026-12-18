// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "netlist.hpp"

namespace ngmcp {

using json = nlohmann::json;

struct Config {
    std::string ngspice = "ngspice";                   // executable, looked up in PATH
    std::vector<std::filesystem::path> roots;          // where simulate_file finds netlists
    // mcp-proxy-server.json: its upload_dir (the shared folder of the proxy) is a root too,
    // read again at every call so that it follows changes of the proxy configuration.
    std::filesystem::path proxy_config;
    std::vector<std::filesystem::path> include_dirs;   // extra directories netlists may read
    bool unsafe = false;                               // skip the netlist checks
    int default_timeout_s = 60;
    int max_timeout_s = 600;
    int default_max_points = 500;
    int max_points_limit = 100000;
    std::size_t max_values = 400000;                   // numbers returned by one call
    std::size_t max_output = 16u << 20;                // ngspice output kept in memory
};

class Server {
public:
    explicit Server(Config cfg);

    // Handles one JSON-RPC message; returns the response, or nothing for notifications.
    std::optional<json> handle(const json& msg);

private:
    json tools() const;
    json call_tool(const std::string& name, const json& args);
    json tool_info();
    json tool_simulate(const json& args);
    json tool_simulate_file(const json& args);

    struct Options {
        std::vector<std::string> vectors;
        int max_points;
        std::string complex_format;
        int precision;
        int timeout_s;
        std::string log;
    };
    Options parse_options(const json& args) const;
    json run(const std::string& netlist,
             const std::filesystem::path& netlist_path,
             const std::filesystem::path& cwd,
             const std::filesystem::path& raw_path,
             const Options& opt,
             const std::vector<std::filesystem::path>& outputs = {},
             const std::filesystem::path& private_dir = {});

    // Reads the proxy configuration (if any) and sets roots_ and policy_.allowed_dirs.
    void refresh_roots();

    Config cfg_;
    PathPolicy policy_;
    std::vector<std::filesystem::path> roots_;  // cfg_.roots + the proxy's upload_dir
    std::string proxy_error_;                   // why the proxy configuration gave no root
};

} // namespace ngmcp
