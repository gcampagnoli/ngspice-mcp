// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
//
// ngspice-mcp: an MCP server (stdio, newline-delimited JSON-RPC) that runs SPICE
// simulations with the local ngspice.

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include "server.hpp"
#include "version.hpp"

namespace {

void usage(std::ostream& os) {
    os << "usage: ngspice-mcp [options]\n"
          "\n"
          "MCP server (stdio) running SPICE simulations with ngspice.\n"
          "\n"
          "  --ngspice PATH       ngspice executable (default: ngspice from PATH, or $NGSPICE_MCP_NGSPICE)\n"
          "  --root DIR           directory whose netlists simulate_file may run (repeatable);\n"
          "                       without any, simulate_file is disabled\n"
          "  --include-dir DIR    extra directory netlists may .include from (repeatable)\n"
          "  --timeout S          default simulation timeout in seconds (default 60)\n"
          "  --max-timeout S      largest timeout a client may ask for (default 600)\n"
          "  --max-points N       default points returned per vector (default 500)\n"
          "  --allow-unsafe       skip the netlist checks (shell commands, paths outside the\n"
          "                       allowed directories): only for trusted clients\n"
          "  --version            print the version and exit\n"
          "  -h, --help           this help\n";
}

int to_int(const char* opt, const char* v) {
    char* end = nullptr;
    const long n = std::strtol(v, &end, 10);
    if (!end || *end || n <= 0 || n > 1000000000) {
        std::cerr << "ngspice-mcp: " << opt << ": not a positive number: " << v << "\n";
        std::exit(2);
    }
    return static_cast<int>(n);
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    std::ios::sync_with_stdio(false);

    ngmcp::Config cfg;
    if (const char* env = std::getenv("NGSPICE_MCP_NGSPICE"); env && *env) cfg.ngspice = env;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "ngspice-mcp: " << a << " needs a value\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--ngspice") cfg.ngspice = value();
        else if (a == "--root") cfg.roots.emplace_back(value());
        else if (a == "--include-dir") cfg.include_dirs.emplace_back(value());
        else if (a == "--timeout") cfg.default_timeout_s = to_int("--timeout", value());
        else if (a == "--max-timeout") cfg.max_timeout_s = to_int("--max-timeout", value());
        else if (a == "--max-points") cfg.default_max_points = to_int("--max-points", value());
        else if (a == "--allow-unsafe") cfg.unsafe = true;
        else if (a == "--version") {
            std::cout << "ngspice-mcp " << NGSPICE_MCP_VERSION << "\n";
            return 0;
        } else if (a == "-h" || a == "--help") {
            usage(std::cout);
            return 0;
        } else {
            std::cerr << "ngspice-mcp: unknown option " << a << "\n";
            usage(std::cerr);
            return 2;
        }
    }
    if (cfg.default_timeout_s > cfg.max_timeout_s) cfg.max_timeout_s = cfg.default_timeout_s;
    if (cfg.default_max_points < 2) cfg.default_max_points = 2;
    if (cfg.default_max_points > cfg.max_points_limit) cfg.max_points_limit = cfg.default_max_points;

    ngmcp::Server server(std::move(cfg));
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
        ngmcp::json msg;
        try {
            msg = ngmcp::json::parse(line);
        } catch (const ngmcp::json::parse_error& e) {
            const ngmcp::json err{{"jsonrpc", "2.0"},
                                  {"id", nullptr},
                                  {"error", {{"code", -32700}, {"message", std::string("parse error: ") + e.what()}}}};
            std::cout << err.dump() << "\n" << std::flush;
            continue;
        }
        if (auto resp = server.handle(msg))
            std::cout << resp->dump(-1, ' ', false, ngmcp::json::error_handler_t::replace) << "\n" << std::flush;
    }
    return 0;
}
