// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "netlist.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace ngmcp {
namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string ltrim(const std::string& s) {
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    return s.substr(b);
}

std::string first_word(const std::string& line) {
    std::istringstream is(line);
    std::string w;
    is >> w;
    return lower(w);
}

// Splits on blanks and quotes.
std::vector<std::string> words(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : line) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == '"' || c == '\'') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

bool looks_like_path(const std::string& t) {
    if (t.empty()) return false;
    if (t[0] == '/' || t[0] == '~') return true;
    return t == ".." || t.rfind("../", 0) == 0 || t.find("/../") != std::string::npos ||
           (t.size() >= 3 && t.compare(t.size() - 3, 3, "/..") == 0);
}

// Control commands whose first argument is a file name.
const std::set<std::string>& file_commands() {
    static const std::set<std::string> s = {
        "write", "wrdata", "wrs2p", "wrnodev", "hardcopy", "gnuplot", "snsave", "fft_write",
    };
    return s;
}

// Control commands whose arguments are all file names.
const std::set<std::string>& files_commands() {
    static const std::set<std::string> s = {"source", "load", "snload"};
    return s;
}

// Control commands where '>' compares instead of redirecting the output.
const std::set<std::string>& expression_commands() {
    static const std::set<std::string> s = {
        "if", "while", "dowhile", "let", "repeat", "else", "end", "foreach", "alter",
        "altermod", "meas", "measure", "define", "compose", "linearize", "break", "continue",
    };
    return s;
}

// Netlist lines that name files: .include FILE, .lib FILE [SECTION], ... file=FILE.
const std::set<std::string>& include_commands() {
    static const std::set<std::string> s = {".include", ".inc", ".incl", ".lib"};
    return s;
}

const std::set<std::string>& denied_commands() {
    static const std::set<std::string> s = {
        "shell", "cd", "edit", "bug", "codemodel", "osdi", "pre_osdi", "pre_codemodel",
        "aspice", "rspice", "rhost", "jobs", "unixcom",
    };
    return s;
}

} // namespace

bool path_within(const fs::path& path, const fs::path& dir) {
    std::error_code ec;
    const fs::path p = fs::weakly_canonical(path, ec);
    if (ec) return false;
    auto pi = p.begin();
    for (auto di = dir.begin(); di != dir.end(); ++di, ++pi) {
        if (di->empty()) continue; // trailing separator
        if (pi == p.end() || *pi != *di) return false;
    }
    return true;
}

bool has_control_block(const std::string& text) {
    std::istringstream is(text);
    std::string line;
    while (std::getline(is, line)) {
        const std::string w = first_word(line);
        if (w == ".control" || w == ".exec") return true;
    }
    return false;
}

std::string check_netlist(const std::string& text, const PathPolicy& policy, const fs::path& base_dir,
                          std::vector<fs::path>* outputs) {
    std::error_code ec;
    const fs::path base = fs::weakly_canonical(base_dir, ec);

    std::istringstream is(text);
    std::string line;
    bool in_control = false;
    int lineno = 0;
    while (std::getline(is, line)) {
        ++lineno;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string body = ltrim(line);
        if (body.empty() || body[0] == '*' || body[0] == '#') continue;
        const std::string w = first_word(body);
        const std::string where = "line " + std::to_string(lineno) + ": ";

        if (w == ".control" || w == ".exec") {
            in_control = true;
            continue;
        }
        if (w == ".endc") {
            in_control = false;
            continue;
        }
        const auto ws = words(body);
        std::vector<std::string> paths; // file names on this line
        std::vector<std::string> outs;  // the ones written
        if (in_control && policy.unsafe) {
            if (file_commands().count(w) && ws.size() > 1) outs.push_back(ws[1]);
        } else if (in_control) {
            if (denied_commands().count(w))
                return where + "the control command '" + w + "' is not allowed";
            for (const auto& t : ws)
                if (lower(t).find("unixcom") != std::string::npos)
                    return where + "'unixcom' (shell commands from the command line) is not allowed";
            if (file_commands().count(w) && ws.size() > 1) {
                paths.push_back(ws[1]);
                outs.push_back(ws[1]);
            }
            if (files_commands().count(w)) paths.insert(paths.end(), ws.begin() + 1, ws.end());
            if (w == "set" || w == "setcs")
                for (const auto& t : ws)
                    for (const auto& part : words(std::regex_replace(t, std::regex("[=()]"), " ")))
                        if (looks_like_path(part)) paths.push_back(part);
            if (!expression_commands().count(w)) {
                // Output redirection: print v(out) > file, echo x >> file
                const auto gt = body.find('>');
                const auto after = gt == std::string::npos ? gt : body.find_first_not_of('>', gt);
                if (after != std::string::npos) {
                    const auto target = words(body.substr(after));
                    if (!target.empty()) {
                        paths.push_back(target[0]);
                        outs.push_back(target[0]);
                    }
                }
            }
        } else if (!policy.unsafe) {
            if (include_commands().count(w) && ws.size() > 1) paths.push_back(ws[1]);
            static const std::regex file_re(R"re(file\s*=\s*"?([^"\s]+))re", std::regex::icase);
            for (std::sregex_iterator it(body.begin(), body.end(), file_re), e; it != e; ++it)
                paths.push_back((*it)[1].str());
        }
        for (const auto& t : paths) {
            if (t.empty()) continue;
            if (t[0] == '~') return where + "home directory paths are not allowed: " + t;
            const fs::path p = t[0] == '/' ? fs::path(t) : base / t;
            bool ok = path_within(p, base);
            for (const auto& d : policy.allowed_dirs) ok = ok || path_within(p, d);
            if (!ok)
                return where + "the path '" + t +
                       "' is outside the working directory and the allowed directories";
        }
        if (outputs)
            for (const auto& t : outs)
                if (!t.empty() && t[0] != '~') outputs->push_back((t[0] == '/' ? fs::path(t) : base / t).lexically_normal());
    }
    return {};
}

LogSummary summarize_log(const std::string& log) {
    LogSummary s;
    static const std::regex value_re(
        R"(^\s*([A-Za-z_][A-Za-z0-9_.#:()\[\]-]*)\s*=\s*([-+]?(?:[0-9]+\.?[0-9]*|\.[0-9]+)(?:[eE][-+]?[0-9]+)?)(?:\s+(.*))?$)");
    std::istringstream is(log);
    std::string line;
    while (std::getline(is, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string l = lower(line);
        if (l.find("error") != std::string::npos) {
            if (s.errors.size() < 50) s.errors.push_back(line);
            continue;
        }
        if (l.find("warning") != std::string::npos) {
            if (s.warnings.size() < 50) s.warnings.push_back(line);
            continue;
        }
        std::smatch m;
        if (std::regex_match(line, m, value_re) && s.values.size() < 500) {
            s.values.push_back(LogValue{m[1].str(), std::strtod(m[2].str().c_str(), nullptr), m[3].str()});
        }
    }
    return s;
}

} // namespace ngmcp
