// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#pragma once

#include <complex>
#include <string>
#include <vector>

namespace ngmcp {

struct RawVector {
    std::string name;   // e.g. time, v(out), i(v1)
    std::string type;   // e.g. time, voltage, current, frequency
    std::vector<double> real;               // real plots
    std::vector<std::complex<double>> cplx; // complex plots
};

struct RawPlot {
    std::string title;
    std::string date;
    std::string name;   // Plotname: e.g. "Transient Analysis"
    bool complex = false;
    std::size_t points = 0;
    std::vector<RawVector> vectors;
};

// Parses a SPICE rawfile as written by ngspice (binary or ASCII; several plots may follow
// one another). A file cut short by an interrupted run keeps the points read so far.
// Throws std::runtime_error on malformed input.
std::vector<RawPlot> parse_rawfile(const std::string& data);
std::vector<RawPlot> read_rawfile(const std::string& path);

} // namespace ngmcp
