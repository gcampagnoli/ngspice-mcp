// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "server.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "process.hpp"
#include "rawfile.hpp"
#include "version.hpp"

namespace fs = std::filesystem;

namespace ngmcp {
namespace {

constexpr double kPi = 3.14159265358979323846;

constexpr const char* kSupportedProtocols[] = {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};

constexpr const char* kInstructions =
    "Runs SPICE simulations with the local ngspice. simulate takes the netlist text (first line is "
    "the title; add .tran/.ac/.dc/.op/.noise analyses and optionally .meas) plus extra files "
    "(models, subcircuits) for .include; simulate_file runs a netlist already on the server, e.g. "
    "one uploaded with proxy__upload. Results come back as vectors decimated to max_points (min/max "
    "computed on every point), .meas results, errors and warnings. Pass vectors to keep only the "
    "ones you need. Netlists with a .control block run that block instead (write results with "
    "'write name.raw' to get them back).";

struct ToolError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

double round_sig(double v, int digits) {
    if (!std::isfinite(v) || v == 0.0) return v;
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*g", digits, v);
    return std::strtod(buf, nullptr);
}

json number(double v, int digits) {
    if (std::isnan(v)) return nullptr;
    if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
    return round_sig(v, digits);
}

// Every point, or max_points of them evenly spread (first and last included).
std::vector<std::size_t> pick_indices(std::size_t n, std::size_t max_points) {
    std::vector<std::size_t> idx;
    if (n <= max_points) {
        for (std::size_t i = 0; i < n; ++i) idx.push_back(i);
        return idx;
    }
    idx.reserve(max_points);
    for (std::size_t k = 0; k < max_points; ++k)
        idx.push_back(static_cast<std::size_t>(std::llround(static_cast<double>(k) * (n - 1) / (max_points - 1))));
    return idx;
}

bool vector_matches(const std::string& name, const std::string& query) {
    const std::string n = lower(name), q = lower(query);
    if (n == q || n == "v(" + q + ")") return true;
    const std::string branch = "#branch";
    if (q.size() > branch.size() && q.compare(q.size() - branch.size(), branch.size(), branch) == 0)
        return n == "i(" + q.substr(0, q.size() - branch.size()) + ")";
    return false;
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw ToolError("cannot read " + p.string());
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void write_file(const fs::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) throw ToolError("cannot write " + p.string());
    f << text;
    if (!f) throw ToolError("cannot write " + p.string());
}

// ngspice wants a final .end (and a title line first, the caller's business).
std::string with_end(std::string text) {
    std::istringstream is(text);
    std::string line, last;
    while (std::getline(is, line)) {
        std::istringstream ls(line);
        std::string w;
        if (ls >> w) last = lower(w);
    }
    if (!text.empty() && text.back() != '\n') text += '\n';
    if (last != ".end") text += ".end\n";
    return text;
}

json result_text(const json& payload, bool is_error) {
    return json{{"content", json::array({json{{"type", "text"}, {"text", payload.dump()}}})},
                {"isError", is_error}};
}

json common_properties() {
    return json{
        {"vectors", {{"type", "array"},
                     {"items", {{"type", "string"}}},
                     {"description", "Vectors to return, e.g. [\"out\", \"v(in)\", \"i(v1)\", \"v1#branch\"]; "
                                     "the scale (time, frequency, sweep) always comes back. Default: all."}}},
        {"max_points", {{"type", "integer"},
                        {"minimum", 2},
                        {"description", "Points returned per vector (evenly decimated, min/max still from "
                                        "every point). Default 500."}}},
        {"complex_format", {{"type", "string"},
                            {"enum", {"db", "magphase", "reim"}},
                            {"description", "Complex results (AC, noise): db = dB + phase in degrees (default), "
                                            "magphase = magnitude + phase, reim = [re, im] pairs."}}},
        {"precision", {{"type", "integer"},
                       {"minimum", 3},
                       {"maximum", 17},
                       {"description", "Significant digits of returned numbers. Default 6."}}},
        {"timeout_s", {{"type", "integer"},
                       {"minimum", 1},
                       {"description", "Seconds before ngspice is killed. Default 60."}}},
        {"log", {{"type", "string"},
                 {"enum", {"auto", "full", "none"}},
                 {"description", "ngspice output: auto = its tail when something went wrong (default), "
                                 "full = all of it, none."}}},
    };
}

} // namespace

Server::Server(Config cfg) : cfg_(std::move(cfg)) {
    policy_.unsafe = cfg_.unsafe;
    for (auto* list : {&cfg_.roots, &cfg_.include_dirs}) {
        for (auto& d : *list) {
            std::error_code ec;
            d = fs::weakly_canonical(d, ec);
        }
    }
    refresh_roots();
}

void Server::refresh_roots() {
    roots_ = cfg_.roots;
    proxy_error_.clear();
    if (!cfg_.proxy_config.empty()) {
        try {
            std::ifstream f(cfg_.proxy_config);
            if (!f) throw std::runtime_error("cannot read " + cfg_.proxy_config.string());
            // mcp-proxy-server.json allows comments.
            const json j = json::parse(f, nullptr, true, true);
            const std::string dir = j.is_object() ? j.value("upload_dir", std::string()) : std::string();
            if (dir.empty()) throw std::runtime_error("no upload_dir in " + cfg_.proxy_config.string());
            fs::path p = dir;
            if (p.is_relative()) p = cfg_.proxy_config.parent_path() / p;  // as the proxy resolves it
            std::error_code ec;
            p = fs::weakly_canonical(p, ec);
            if (std::find(roots_.begin(), roots_.end(), p) == roots_.end()) roots_.push_back(p);
        } catch (const std::exception& e) {
            proxy_error_ = std::string("proxy configuration: ") + e.what();
        }
    }
    policy_.allowed_dirs = roots_;
    policy_.allowed_dirs.insert(policy_.allowed_dirs.end(), cfg_.include_dirs.begin(), cfg_.include_dirs.end());
}

std::optional<json> Server::handle(const json& msg) {
    if (!msg.is_object() || !msg.contains("method")) {
        if (msg.is_object() && msg.contains("id")) {
            // A response to a request we never sent: ignore it.
            return std::nullopt;
        }
        return json{{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32600}, {"message", "invalid request"}}}};
    }
    const std::string method = msg.value("method", "");
    const bool notification = !msg.contains("id");
    const json id = notification ? json() : msg["id"];
    const json params = msg.value("params", json::object());

    auto reply = [&](json result) -> std::optional<json> {
        if (notification) return std::nullopt;
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
    };
    auto fail = [&](int code, const std::string& message) -> std::optional<json> {
        if (notification) return std::nullopt;
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
    };

    try {
        if (method == "initialize") {
            std::string version = kSupportedProtocols[0];
            const std::string asked = params.value("protocolVersion", "");
            for (const char* v : kSupportedProtocols)
                if (asked == v) version = v;
            return reply({{"protocolVersion", version},
                          {"capabilities", {{"tools", {{"listChanged", false}}}}},
                          {"serverInfo", {{"name", "ngspice-mcp"}, {"version", NGSPICE_MCP_VERSION}}},
                          {"instructions", kInstructions}});
        }
        if (method == "ping") return reply(json::object());
        if (method == "tools/list") return reply({{"tools", tools()}});
        if (method == "tools/call") {
            const std::string name = params.value("name", "");
            json args = params.value("arguments", json::object());
            if (args.is_null()) args = json::object();
            if (!args.is_object()) return fail(-32602, "arguments must be an object");
            return reply(call_tool(name, args));
        }
        if (method == "resources/list") return reply({{"resources", json::array()}});
        if (method == "prompts/list") return reply({{"prompts", json::array()}});
        if (method.rfind("notifications/", 0) == 0) return std::nullopt;
        return fail(-32601, "method not found: " + method);
    } catch (const std::exception& e) {
        return fail(-32603, e.what());
    }
}

json Server::tools() const {
    json simulate_props = common_properties();
    simulate_props["netlist"] = {
        {"type", "string"},
        {"description", "SPICE netlist. The first line is the title. Include the analyses "
                        "(.op, .tran, .ac, .dc, .noise, ...) and optionally .meas statements; .end is "
                        "added when missing."}};
    simulate_props["files"] = {
        {"type", "object"},
        {"additionalProperties", {{"type", "string"}}},
        {"description", "Extra files written next to the netlist, by relative name: model "
                        "libraries, subcircuits, PWL data, ... e.g. {\"models/opamp.lib\": \"...\"} "
                        "for '.include models/opamp.lib'."}};

    json file_props = common_properties();
    file_props["path"] = {
        {"type", "string"},
        {"description", "Netlist on the server: an absolute path, or a path relative to one of the "
                        "directories ngspice_info lists as roots. It runs in its own directory, so "
                        "relative .include files are found next to it."}};
    file_props["save_raw"] = {
        {"type", "boolean"},
        {"description", "Also keep the full-resolution results as NAME.raw next to the netlist "
                        "(download it, e.g. with proxy__download). Default false. Files the netlist's "
                        ".control block writes (wrdata, write, ...) are listed in written_files; their "
                        "directories are created when missing."}};

    return json::array({
        json{{"name", "ngspice_info"},
             {"description", "ngspice version, the directories simulate_file may use and the limits of "
                             "this server."},
             {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
             {"annotations", {{"readOnlyHint", true}}}},
        json{{"name", "simulate"},
             {"description", "Run a SPICE netlist with ngspice (batch mode) and return the analysis "
                             "vectors, .meas results, errors and warnings."},
             {"inputSchema", {{"type", "object"}, {"properties", simulate_props}, {"required", {"netlist"}}}}},
        json{{"name", "simulate_file"},
             {"description", "Run a netlist file that is already on the server (for instance uploaded "
                             "with proxy__upload) and return its results like simulate."},
             {"inputSchema", {{"type", "object"}, {"properties", file_props}, {"required", {"path"}}}}},
    });
}

json Server::call_tool(const std::string& name, const json& args) {
    try {
        if (name == "ngspice_info") return tool_info();
        if (name == "simulate") return tool_simulate(args);
        if (name == "simulate_file") return tool_simulate_file(args);
        return result_text(json{{"error", "unknown tool: " + name}}, true);
    } catch (const ToolError& e) {
        return result_text(json{{"ok", false}, {"error", e.what()}}, true);
    } catch (const json::exception& e) {
        return result_text(json{{"ok", false}, {"error", std::string("bad arguments: ") + e.what()}}, true);
    }
}

json Server::tool_info() {
    refresh_roots();
    TempDir tmp;
    const auto r = run_process({cfg_.ngspice, "-v"}, tmp.path(), 10000, 65536);
    json roots = json::array(), includes = json::array();
    for (const auto& d : roots_) roots.push_back(d.string());
    for (const auto& d : cfg_.include_dirs) includes.push_back(d.string());
    json info{
        {"server", std::string("ngspice-mcp ") + NGSPICE_MCP_VERSION},
        {"ngspice", cfg_.ngspice},
        {"roots", roots},
        {"include_dirs", includes},
        {"netlist_checks", !cfg_.unsafe},
        {"default_timeout_s", cfg_.default_timeout_s},
        {"max_timeout_s", cfg_.max_timeout_s},
        {"default_max_points", cfg_.default_max_points},
        {"max_points", cfg_.max_points_limit},
    };
    if (!cfg_.proxy_config.empty()) info["proxy_config"] = cfg_.proxy_config.string();
    if (!proxy_error_.empty()) info["roots_error"] = proxy_error_;
    if (!r.started) {
        info["error"] = r.error;
        return result_text(info, true);
    }
    // ngspice -v prints a banner; keep its non-empty lines.
    std::string version;
    std::istringstream is(r.output);
    std::string line;
    while (std::getline(is, line)) {
        const auto b = line.find_first_not_of(" \t*\r");
        if (b == std::string::npos) continue;
        const auto e = line.find_last_not_of(" \t*\r");
        if (!version.empty()) version += '\n';
        version += line.substr(b, e - b + 1);
    }
    info["version"] = version;
    return result_text(info, false);
}

Server::Options Server::parse_options(const json& args) const {
    Options o;
    if (args.contains("vectors") && !args["vectors"].is_null()) {
        if (!args["vectors"].is_array()) throw ToolError("vectors must be an array of strings");
        for (const auto& v : args["vectors"]) {
            if (!v.is_string()) throw ToolError("vectors must be an array of strings");
            o.vectors.push_back(v.get<std::string>());
        }
    }
    o.max_points = args.value("max_points", cfg_.default_max_points);
    o.max_points = std::clamp(o.max_points, 2, cfg_.max_points_limit);
    o.complex_format = args.value("complex_format", std::string("db"));
    if (o.complex_format != "db" && o.complex_format != "magphase" && o.complex_format != "reim")
        throw ToolError("complex_format must be db, magphase or reim");
    o.precision = std::clamp(args.value("precision", 6), 3, 17);
    o.timeout_s = std::clamp(args.value("timeout_s", cfg_.default_timeout_s), 1, cfg_.max_timeout_s);
    o.log = args.value("log", std::string("auto"));
    if (o.log != "auto" && o.log != "full" && o.log != "none") throw ToolError("log must be auto, full or none");
    return o;
}

json Server::tool_simulate(const json& args) {
    if (!args.contains("netlist") || !args["netlist"].is_string()) throw ToolError("netlist (string) is required");
    const Options opt = parse_options(args);
    const std::string netlist = with_end(args["netlist"].get<std::string>());
    refresh_roots();  // the shared folder may be .included from

    TempDir tmp;
    const fs::path dir = tmp.path();
    const fs::path cir = dir / "circuit.cir";

    if (args.contains("files") && !args["files"].is_null()) {
        if (!args["files"].is_object()) throw ToolError("files must be an object {name: content}");
        for (const auto& [name, content] : args["files"].items()) {
            if (!content.is_string()) throw ToolError("files: the content of '" + name + "' must be a string");
            const fs::path rel = fs::path(name).lexically_normal();
            if (name.empty() || rel.is_absolute() || rel.empty() || *rel.begin() == ".." || rel == "circuit.cir")
                throw ToolError("files: invalid name '" + name + "' (relative, no '..', not circuit.cir)");
            const std::string text = content.get<std::string>();
            const std::string why = check_netlist(text, policy_, dir);
            if (!why.empty()) throw ToolError("files: " + name + ": " + why);
            fs::create_directories((dir / rel).parent_path());
            write_file(dir / rel, text);
        }
    }

    std::vector<fs::path> outputs;
    const std::string why = check_netlist(netlist, policy_, dir, &outputs);
    if (!why.empty()) throw ToolError("netlist refused: " + why);
    write_file(cir, netlist);
    // Files written in the temporary directory are gone after the call: only the ones in
    // the shared folder are reported.
    json out = run(netlist, cir, dir, dir / "result.raw", opt, outputs, dir);
    return result_text(out, !out.value("ok", false));
}

json Server::tool_simulate_file(const json& args) {
    if (!args.contains("path") || !args["path"].is_string()) throw ToolError("path (string) is required");
    refresh_roots();
    if (roots_.empty() && !cfg_.unsafe)
        throw ToolError(proxy_error_.empty()
                            ? "simulate_file is disabled: the server was started without --root or --proxy-config"
                            : "simulate_file is disabled: " + proxy_error_);
    const Options opt = parse_options(args);
    const fs::path asked = args["path"].get<std::string>();

    fs::path file;
    std::error_code ec;
    if (asked.is_absolute()) {
        file = fs::weakly_canonical(asked, ec);
    } else {
        for (const auto& r : roots_) {
            const fs::path cand = fs::weakly_canonical(r / asked, ec);
            if (!ec && fs::is_regular_file(cand, ec)) {
                file = cand;
                break;
            }
        }
    }
    if (file.empty() || !fs::is_regular_file(file, ec)) {
        std::string where;
        for (const auto& r : roots_) where += (where.empty() ? "" : ", ") + r.string();
        throw ToolError("no such netlist file: " + asked.string() + " (roots: " + (where.empty() ? "none" : where) +
                        (asked.is_absolute() ? "" : "; relative paths are relative to a root") + ")");
    }
    bool inside = cfg_.unsafe;
    for (const auto& r : roots_) inside = inside || path_within(file, r);
    if (!inside) throw ToolError("the file " + file.string() + " is outside the allowed roots");

    const fs::path dir = file.parent_path();
    const std::string text = read_file(file);
    std::vector<fs::path> outputs;
    const std::string why = check_netlist(text, policy_, dir, &outputs);
    if (!why.empty()) throw ToolError("netlist refused: " + why);

    TempDir tmp;
    const bool save = args.value("save_raw", false);
    fs::path raw = save ? dir / (file.stem().string() + ".raw") : tmp.path() / "result.raw";
    // ngspice wants the .end: run a copy that has it if the file lacks one.
    fs::path cir = file;
    const std::string full = with_end(text);
    if (full != text) {
        cir = tmp.path() / file.filename();
        write_file(cir, full);
    }
    json out = run(full, cir, dir, raw, opt, outputs);
    if (save && fs::exists(raw, ec)) out["raw_file"] = raw.string();
    return result_text(out, !out.value("ok", false));
}

json Server::run(const std::string& netlist, const fs::path& netlist_path, const fs::path& cwd,
                 const fs::path& raw_path, const Options& opt, const std::vector<fs::path>& outputs,
                 const fs::path& private_dir) {
    const bool control = has_control_block(netlist);
    std::error_code ec;
    fs::remove(raw_path, ec);
    // ngspice does not create directories: make the ones the output files go to
    // (check_netlist already kept them inside the allowed directories).
    for (const auto& o : outputs) fs::create_directories(o.parent_path(), ec);

    // -b batch, -n no .spiceinit (the system spinit with the code models is still read),
    // -r rawfile for the dot analyses. A .control block writes its own files.
    std::vector<std::string> argv{cfg_.ngspice, "-b", "-n"};
    if (!control) {
        argv.push_back("-r");
        argv.push_back(raw_path.string());
    }
    argv.push_back(netlist_path.string());

    const auto started = std::chrono::steady_clock::now();
    const auto start_time = fs::file_time_type::clock::now();
    const ProcessResult pr = run_process(argv, cwd, opt.timeout_s * 1000, cfg_.max_output);
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

    json out;
    if (!pr.started) {
        out["ok"] = false;
        out["error"] = pr.error;
        return out;
    }

    // Results: the -r rawfile, or the rawfiles a .control block wrote in the working directory.
    std::vector<fs::path> raws;
    if (!control) {
        if (fs::exists(raw_path, ec)) raws.push_back(raw_path);
    } else {
        for (const auto& e : fs::directory_iterator(cwd, ec)) {
            if (!e.is_regular_file() || lower(e.path().extension().string()) != ".raw") continue;
            // Files that existed before the run belong to someone else (simulate_file).
            if (e.last_write_time(ec) + std::chrono::seconds(2) < start_time) continue;
            raws.push_back(e.path());
        }
        std::sort(raws.begin(), raws.end());
    }

    std::vector<RawPlot> plots;
    std::vector<std::string> raw_errors;
    json raw_names = json::array();
    for (const auto& r : raws) {
        try {
            auto p = read_rawfile(r.string());
            for (auto& x : p) plots.push_back(std::move(x));
            if (control) raw_names.push_back(r.filename().string());
        } catch (const std::exception& e) {
            raw_errors.push_back(r.filename().string() + ": " + e.what());
        }
    }

    // How many points each vector gets, within the per-call budget.
    std::size_t selected_total = 0;
    std::vector<std::vector<std::size_t>> selected(plots.size());
    json missing = json::array();
    for (const auto& q : opt.vectors) {
        bool found = false;
        for (const auto& p : plots)
            for (const auto& v : p.vectors) found = found || vector_matches(v.name, q);
        if (!found) missing.push_back(q);
    }
    for (std::size_t i = 0; i < plots.size(); ++i) {
        const auto& p = plots[i];
        for (std::size_t k = 0; k < p.vectors.size(); ++k) {
            bool keep = opt.vectors.empty() || k == 0;
            for (const auto& q : opt.vectors) keep = keep || vector_matches(p.vectors[k].name, q);
            if (keep) selected[i].push_back(k);
        }
        selected_total += selected[i].size() * (p.complex ? 2 : 1);
    }
    std::size_t max_points = static_cast<std::size_t>(opt.max_points);
    if (selected_total > 0 && max_points * selected_total > cfg_.max_values)
        max_points = std::max<std::size_t>(2, cfg_.max_values / selected_total);

    json jplots = json::array();
    for (std::size_t i = 0; i < plots.size(); ++i) {
        const auto& p = plots[i];
        const auto idx = pick_indices(p.points, max_points);
        json jp{{"name", p.name}, {"title", p.title}, {"complex", p.complex}, {"points", p.points},
                {"returned_points", idx.size()}};
        json jv = json::array();
        for (std::size_t k : selected[i]) {
            const auto& v = p.vectors[k];
            json o{{"name", v.name}, {"type", v.type}};
            const bool real_scale = p.complex && k == 0 &&
                                    std::all_of(v.cplx.begin(), v.cplx.end(), [](auto c) { return c.imag() == 0.0; });
            if (!p.complex || real_scale) {
                std::vector<double> vals;
                if (!p.complex) vals = v.real;
                else for (auto c : v.cplx) vals.push_back(c.real());
                if (!vals.empty()) {
                    const auto [mn, mx] = std::minmax_element(vals.begin(), vals.end());
                    o["min"] = number(*mn, opt.precision);
                    o["max"] = number(*mx, opt.precision);
                    o["last"] = number(vals.back(), opt.precision);
                }
                json a = json::array();
                for (auto j : idx) a.push_back(number(vals[j], opt.precision));
                o["values"] = std::move(a);
            } else if (opt.complex_format == "reim") {
                json a = json::array();
                for (auto j : idx)
                    a.push_back(json::array({number(v.cplx[j].real(), opt.precision),
                                             number(v.cplx[j].imag(), opt.precision)}));
                o["values"] = std::move(a);
            } else {
                const bool db = opt.complex_format == "db";
                json mag = json::array(), ph = json::array();
                double peak = -HUGE_VAL;
                for (const auto& c : v.cplx) peak = std::max(peak, std::abs(c));
                for (auto j : idx) {
                    const double m = std::abs(v.cplx[j]);
                    mag.push_back(number(db ? 20.0 * std::log10(m) : m, opt.precision));
                    ph.push_back(number(std::arg(v.cplx[j]) * 180.0 / kPi, opt.precision));
                }
                if (!v.cplx.empty()) o[db ? "max_db" : "max_mag"] = number(db ? 20.0 * std::log10(peak) : peak, opt.precision);
                o[db ? "db" : "mag"] = std::move(mag);
                o["phase_deg"] = std::move(ph);
            }
            jv.push_back(std::move(o));
        }
        jp["vectors"] = std::move(jv);
        jplots.push_back(std::move(jp));
    }

    const LogSummary log = summarize_log(pr.output);
    const bool ok = !pr.timed_out && pr.exited && pr.exit_code == 0 && raw_errors.empty() &&
                    (control || !plots.empty());

    out["ok"] = ok;
    if (pr.cancelled) out["error"] = "interrupted: the server is closing";
    else if (pr.timed_out) out["error"] = "ngspice killed after " + std::to_string(opt.timeout_s) + " s (timeout_s)";
    else if (!pr.exited) out["error"] = "ngspice died with signal " + std::to_string(pr.signal);
    else if (pr.exit_code != 0) out["error"] = "ngspice exited with status " + std::to_string(pr.exit_code);
    else if (!control && plots.empty()) out["error"] = "no results: does the netlist have an analysis (.op, .tran, .ac, ...)?";
    out["elapsed_s"] = round_sig(elapsed, 3);
    if (control) out["mode"] = "control";
    if (control) out["raw_files"] = raw_names;
    out["plots"] = std::move(jplots);
    if (!missing.empty()) out["missing_vectors"] = missing;
    json written = json::array();
    const fs::path priv = private_dir.empty() ? fs::path() : fs::weakly_canonical(private_dir, ec);
    for (const auto& o : outputs) {
        if (!priv.empty() && path_within(o, priv)) continue;
        if (!fs::is_regular_file(o, ec) || fs::last_write_time(o, ec) + std::chrono::seconds(2) < start_time) continue;
        if (std::find(written.begin(), written.end(), o.string()) == written.end()) written.push_back(o.string());
    }
    if (!written.empty()) out["written_files"] = std::move(written);
    if (max_points < static_cast<std::size_t>(opt.max_points)) out["max_points_reduced_to"] = max_points;

    json meas = json::array();
    for (const auto& v : log.values) {
        json m{{"name", v.name}, {"value", number(v.value, opt.precision)}};
        if (!v.extra.empty()) m["details"] = v.extra;
        meas.push_back(std::move(m));
    }
    out["measurements"] = std::move(meas);
    json errors = log.errors;
    for (const auto& e : raw_errors) errors.push_back("rawfile " + e);
    out["errors"] = std::move(errors);
    out["warnings"] = log.warnings;

    const bool troubled = !ok || !log.errors.empty();
    if (opt.log == "full" || (opt.log == "auto" && troubled)) {
        const std::size_t limit = opt.log == "full" ? 200000 : 6000;
        std::string text = pr.output;
        if (text.size() > limit) text = "[...]\n" + text.substr(text.size() - limit);
        out["log"] = text;
        if (pr.output_truncated) out["log_truncated"] = true;
    }
    return out;
}

} // namespace ngmcp
