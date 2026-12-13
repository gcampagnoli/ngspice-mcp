// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "rawfile.hpp"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace ngmcp {
namespace {

std::string trim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

class Reader {
public:
    explicit Reader(const std::string& d) : d_(d) {}
    bool eof() const { return pos_ >= d_.size(); }
    std::size_t pos() const { return pos_; }
    void seek(std::size_t p) { pos_ = p; }
    std::size_t left() const { return d_.size() - pos_; }
    const char* ptr() const { return d_.data() + pos_; }

    std::string line() {
        const std::size_t nl = d_.find('\n', pos_);
        std::string s = d_.substr(pos_, nl == std::string::npos ? std::string::npos : nl - pos_);
        pos_ = nl == std::string::npos ? d_.size() : nl + 1;
        if (!s.empty() && s.back() == '\r') s.pop_back();
        return s;
    }

    void skip_blank() {
        while (pos_ < d_.size() && std::isspace(static_cast<unsigned char>(d_[pos_]))) ++pos_;
    }

    bool starts_with(const char* s) const { return d_.compare(pos_, std::strlen(s), s) == 0; }

private:
    const std::string& d_;
    std::size_t pos_ = 0;
};

bool parse_double(const std::string& s, double& v) {
    if (s.empty()) return false;
    char* end = nullptr;
    v = std::strtod(s.c_str(), &end);
    return end && *end == '\0';
}

void reserve(RawPlot& p, std::size_t n) {
    for (auto& v : p.vectors) {
        if (p.complex) v.cplx.reserve(n);
        else v.real.reserve(n);
    }
}

void read_binary(Reader& r, RawPlot& p, std::size_t declared) {
    const std::size_t nvars = p.vectors.size();
    const std::size_t stride = nvars * (p.complex ? 2 : 1) * sizeof(double);
    std::size_t n = stride ? r.left() / stride : 0;
    if (declared < n) n = declared;
    reserve(p, n);
    const char* src = r.ptr();
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t k = 0; k < nvars; ++k) {
            double a;
            std::memcpy(&a, src, sizeof a);
            src += sizeof a;
            if (p.complex) {
                double b;
                std::memcpy(&b, src, sizeof b);
                src += sizeof b;
                p.vectors[k].cplx.emplace_back(a, b);
            } else {
                p.vectors[k].real.push_back(a);
            }
        }
    }
    p.points = n;
    r.seek(r.pos() + n * stride);
}

// ASCII values: for each point an index, then one value per variable ("re,im" when complex).
void read_ascii(Reader& r, RawPlot& p, std::size_t declared) {
    const std::size_t nvars = p.vectors.size();
    reserve(p, declared < 1000000 ? declared : 1000000);
    std::size_t n = 0;
    while (n < declared) {
        r.skip_blank();
        if (r.eof() || r.starts_with("Title:")) break;
        std::size_t point_start = r.pos();
        std::string idx = r.line();
        // The index and the first value share a line: "0\t1.000e+00".
        std::istringstream first(idx);
        std::string index_tok, value_tok;
        first >> index_tok >> value_tok;
        std::vector<std::string> toks;
        if (!value_tok.empty()) toks.push_back(value_tok);
        while (toks.size() < nvars) {
            r.skip_blank();
            if (r.eof() || r.starts_with("Title:")) break;
            toks.push_back(trim(r.line()));
        }
        if (toks.size() < nvars) {
            r.seek(point_start);
            break;
        }
        for (std::size_t k = 0; k < nvars; ++k) {
            const std::string& t = toks[k];
            if (p.complex) {
                const auto comma = t.find(',');
                double a = 0, b = 0;
                if (!parse_double(t.substr(0, comma), a) ||
                    (comma != std::string::npos && !parse_double(t.substr(comma + 1), b)))
                    throw std::runtime_error("rawfile: bad complex value '" + t + "'");
                p.vectors[k].cplx.emplace_back(a, b);
            } else {
                double a = 0;
                if (!parse_double(t, a)) throw std::runtime_error("rawfile: bad value '" + t + "'");
                p.vectors[k].real.push_back(a);
            }
        }
        ++n;
    }
    p.points = n;
}

} // namespace

std::vector<RawPlot> parse_rawfile(const std::string& data) {
    std::vector<RawPlot> plots;
    Reader r(data);
    for (;;) {
        r.skip_blank();
        if (r.eof()) break;
        RawPlot p;
        std::size_t nvars = 0, npoints = 0;
        bool have_vars = false;
        bool binary = false, ascii = false;
        while (!r.eof()) {
            const std::string ln = r.line();
            const auto colon = ln.find(':');
            if (colon == std::string::npos) {
                if (trim(ln).empty()) continue;
                throw std::runtime_error("rawfile: unexpected header line '" + ln + "'");
            }
            const std::string key = lower(trim(ln.substr(0, colon)));
            const std::string val = trim(ln.substr(colon + 1));
            if (key == "title") p.title = val;
            else if (key == "date") p.date = val;
            else if (key == "plotname") p.name = val;
            else if (key == "flags") p.complex = lower(val).find("complex") != std::string::npos;
            else if (key == "no. variables") nvars = std::strtoul(val.c_str(), nullptr, 10);
            else if (key == "no. points") npoints = std::strtoul(val.c_str(), nullptr, 10);
            else if (key == "variables") {
                have_vars = true;
                // The first variable may share the line: "Variables: 0 time time".
                std::vector<std::string> lines;
                if (!val.empty()) lines.push_back(val);
                while (lines.size() < nvars && !r.eof()) lines.push_back(r.line());
                for (const auto& vl : lines) {
                    std::istringstream is(vl);
                    std::string idx, name, type;
                    is >> idx >> name >> type;
                    if (name.empty()) throw std::runtime_error("rawfile: bad variable line '" + vl + "'");
                    p.vectors.push_back(RawVector{name, type, {}, {}});
                }
            } else if (key == "binary") {
                binary = true;
                break;
            } else if (key == "values") {
                ascii = true;
                break;
            }
            // Command:, Option:, Dimensions: ... are ignored.
        }
        if (!binary && !ascii) {
            if (!have_vars) break; // trailing garbage without a plot
            throw std::runtime_error("rawfile: missing Binary:/Values: section");
        }
        if (!have_vars || p.vectors.size() != nvars || nvars == 0)
            throw std::runtime_error("rawfile: variable list does not match 'No. Variables'");
        if (binary) read_binary(r, p, npoints);
        else read_ascii(r, p, npoints);
        plots.push_back(std::move(p));
        r.skip_blank();
        if (!r.eof() && !r.starts_with("Title:")) {
            // Bytes after a truncated binary block: nothing more can be trusted.
            break;
        }
    }
    return plots;
}

std::vector<RawPlot> read_rawfile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return parse_rawfile(ss.str());
}

} // namespace ngmcp
