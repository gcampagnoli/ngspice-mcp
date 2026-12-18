#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Stand-in for ngspice in the tests: understands -v and "-b -n [-r RAW] NETLIST" and writes
rawfiles of the shape ngspice writes. Keywords in the netlist pick the behaviour:
.tran -> real transient plot (binary), .ac -> complex AC plot (binary), ASCIIRAW -> ASCII
instead, .meas -> a measurement line, SLEEP -> hang, FAIL -> exit 1, .control -> writes
ctl.raw (ASCII) in the working directory."""
import math
import os
import struct
import sys
import time


def header(title, plotname, flags, variables, points, fmt):
    lines = [
        f"Title: {title}",
        "Date: Thu Jan  1 00:00:00  2026",
        f"Plotname: {plotname}",
        f"Flags: {flags}",
        f"No. Variables: {len(variables)}",
        f"No. Points: {points}",
        "Variables:",
    ]
    for i, (name, typ) in enumerate(variables):
        lines.append(f"\t{i}\t{name}\t{typ}")
    lines.append("Binary:" if fmt == "binary" else "Values:")
    return ("\n".join(lines) + "\n").encode()


def tran_plot(fmt, n=1001):
    variables = [("time", "time"), ("v(in)", "voltage"), ("v(out)", "voltage"), ("i(v1)", "current")]
    out = header("rc test", "Transient Analysis", "real", variables, n, fmt)
    tau = 1e-3
    for k in range(n):
        t = 5e-3 * k / (n - 1)
        vout = 1 - math.exp(-t / tau)
        row = [t, 1.0, vout, -(1.0 - vout) / 1000]
        if fmt == "binary":
            out += struct.pack("<%dd" % len(row), *row)
        else:
            out += (f" {k}\t{row[0]:.15e}\n" + "".join(f"\t{v:.15e}\n" for v in row[1:])).encode()
    return out


def ac_plot(fmt, n=61):
    variables = [("frequency", "frequency"), ("v(out)", "voltage")]
    out = header("rc test", "AC Analysis", "complex", variables, n, fmt)
    for k in range(n):
        f = 10 ** (1 + 5 * k / (n - 1))
        h = 1 / complex(1, 2 * math.pi * f * 1e-3)
        vals = [complex(f, 0), h]
        if fmt == "binary":
            for v in vals:
                out += struct.pack("<2d", v.real, v.imag)
        else:
            out += (f" {k}\t{vals[0].real:.15e},{vals[0].imag:.15e}\n"
                    f"\t{vals[1].real:.15e},{vals[1].imag:.15e}\n").encode()
    return out


def main():
    args = sys.argv[1:]
    if args == ["-v"]:
        print("******\n** ngspice-99 : fake ngspice for the tests\n******")
        return 0
    raw = None
    netlist = None
    i = 0
    while i < len(args):
        if args[i] == "-r":
            raw = args[i + 1]
            i += 2
        elif args[i] in ("-b", "-n"):
            i += 1
        else:
            netlist = args[i]
            i += 1
    with open(netlist) as f:
        text = f.read()
    print(f"Circuit: {text.splitlines()[0]}")
    print("Doing analysis at TEMP = 27.000000 and TNOM = 27.000000")
    if "SLEEP" in text:
        pidfile = os.environ.get("FAKE_NGSPICE_PIDFILE")
        if pidfile:  # lets a test see whether this process is still there
            with open(pidfile, "w") as f:
                f.write(str(os.getpid()))
        time.sleep(60)
    if "FAIL" in text:
        print("Error: unknown subckt: xfoo")
        return 1
    fmt = "ascii" if "ASCIIRAW" in text else "binary"
    lower = text.lower()
    if ".control" in lower:
        for ln in text.splitlines():
            w = ln.split()
            if len(w) > 1 and w[0].lower() in ("wrdata", "write") and not w[1].endswith(".raw"):
                with open(w[1], "w") as f:  # fails like ngspice if the directory is missing
                    f.write("0 0\n")
        with open("ctl.raw", "wb") as f:
            f.write(tran_plot("ascii", 11))
        print("vmax                =  9.932621e-01 at=  5.000000e-03")
        return 0
    data = b""
    if ".tran" in lower:
        data += tran_plot(fmt)
    if ".ac" in lower:
        data += ac_plot(fmt)
    if ".meas" in lower:
        print("trise               =  2.197225e-03 targ=  2.302585e-03 trig=  1.053605e-04")
    if "TRUNCATE" in text:
        data = data[: len(data) - 1000]
    if raw and data:
        with open(raw, "wb") as f:
            f.write(data)
    print("Warning: fake warning")
    return 0


if __name__ == "__main__":
    sys.exit(main())
