#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Tests of ngspice-mcp: MCP protocol, rawfile parsing (binary and ASCII), decimation,
vector selection, netlist checks and timeouts against tests/fake_ngspice.py; then, if ngspice
is installed, a few real simulations.

usage: test_server.py PATH/TO/ngspice-mcp"""
import json
import math
import os
import shutil
import stat
import subprocess
import sys
import signal
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
failures = 0


def check(cond, what):
    global failures
    if cond:
        print(f"ok   {what}")
    else:
        failures += 1
        print(f"FAIL {what}")


class Client:
    def __init__(self, argv):
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.next_id = 0

    def request(self, method, params=None):
        self.next_id += 1
        msg = {"jsonrpc": "2.0", "id": self.next_id, "method": method}
        if params is not None:
            msg["params"] = params
        self.p.stdin.write(json.dumps(msg) + "\n")
        self.p.stdin.flush()
        resp = json.loads(self.p.stdout.readline())
        assert resp["id"] == self.next_id, resp
        return resp

    def notify(self, method):
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "method": method}) + "\n")
        self.p.stdin.flush()

    def call(self, tool, args):
        r = self.request("tools/call", {"name": tool, "arguments": args})["result"]
        return json.loads(r["content"][0]["text"]), r["isError"]

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=10)


def closing_tests(server, work):
    """SIGTERM while ngspice runs: the server kills it, removes its temporary directory and leaves at once."""
    wrapper = os.path.join(work, "ngspice")
    tmp = os.path.join(work, "closing-tmp")
    os.makedirs(tmp)
    pidfile = os.path.join(work, "ngspice.pid")
    env = dict(os.environ, FAKE_NGSPICE_PIDFILE=pidfile, TMPDIR=tmp)
    p = subprocess.Popen([server, "--ngspice", wrapper], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                         env=env)
    msg = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
           "params": {"name": "simulate", "arguments": {"netlist": "slow\nSLEEP\n.tran 1 2\n", "timeout_s": 30}}}
    p.stdin.write(json.dumps(msg) + "\n")
    p.stdin.flush()
    deadline = time.time() + 15
    while not (os.path.exists(pidfile) and os.path.getsize(pidfile) > 0) and time.time() < deadline:
        time.sleep(0.05)
    check(os.path.exists(pidfile), "closing: ngspice is running")
    child = int(open(pidfile).read()) if os.path.exists(pidfile) and os.path.getsize(pidfile) > 0 else 0
    t0 = time.time()
    p.send_signal(signal.SIGTERM)
    try:
        rc = p.wait(timeout=10)
    except subprocess.TimeoutExpired:
        p.kill()
        rc = None
    took = time.time() - t0
    check(rc == 128 + signal.SIGTERM, f"closing: SIGTERM ends the server (exit code {rc})")
    check(took < 3, f"closing: it left in {took:.2f} s while ngspice was running")
    gone = True
    if child:
        try:
            os.kill(child, 0)
            gone = False
        except ProcessLookupError:
            pass
    check(child and gone, "closing: the ngspice that was running is gone")
    check(os.listdir(tmp) == [], f"closing: no temporary directory left ({os.listdir(tmp)})")

    # Idle: SIGINT ends the server at once.
    p = subprocess.Popen([server, "--ngspice", wrapper], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                         env=env)
    time.sleep(0.3)
    t0 = time.time()
    p.send_signal(signal.SIGINT)
    try:
        rc = p.wait(timeout=10)
    except subprocess.TimeoutExpired:
        p.kill()
        rc = None
    check(rc == 128 + signal.SIGINT and time.time() - t0 < 3, f"closing: SIGINT ends an idle server (exit code {rc})")


def fake_tests(server, work):
    wrapper = os.path.join(work, "ngspice")
    with open(wrapper, "w") as f:
        f.write(f'#!/bin/sh\nexec "{sys.executable}" "{os.path.join(HERE, "fake_ngspice.py")}" "$@"\n')
    os.chmod(wrapper, os.stat(wrapper).st_mode | stat.S_IEXEC)
    root = os.path.join(work, "root")
    os.makedirs(os.path.join(root, "client1"))
    with open(os.path.join(root, "client1", "rc.cir"), "w") as f:
        f.write("rc from file\nR1 in out 1k\nC1 out 0 1u\nV1 in 0 1\n.tran 1u 5m\n")

    c = Client([server, "--ngspice", wrapper, "--root", root, "--max-timeout", "5"])
    init = c.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                    "clientInfo": {"name": "test", "version": "0"}})["result"]
    check(init["protocolVersion"] == "2025-06-18", "initialize echoes a supported protocol version")
    check(init["serverInfo"]["name"] == "ngspice-mcp", "serverInfo")
    c.notify("notifications/initialized")
    tools = {t["name"] for t in c.request("tools/list")["result"]["tools"]}
    check(tools == {"ngspice_info", "simulate", "simulate_file"}, "tools/list")
    check(c.request("ping")["result"] == {}, "ping")
    check(c.request("no/such")["error"]["code"] == -32601, "unknown method")

    info, err = c.call("ngspice_info", {})
    check(not err and "ngspice-99" in info["version"], "ngspice_info version")

    rc = "rc test\nR1 in out 1k\nC1 out 0 1u\nV1 in 0 1\n.tran 1u 5m\n.meas tran trise trig v(out) val=0.1 rise=1 targ v(out) val=0.9 rise=1\n"
    r, err = c.call("simulate", {"netlist": rc, "max_points": 101})
    check(not err and r["ok"], "simulate transient")
    plot = r["plots"][0]
    check(plot["name"] == "Transient Analysis" and plot["points"] == 1001 and plot["returned_points"] == 101,
          "transient: 1001 points decimated to 101")
    vec = {v["name"]: v for v in plot["vectors"]}
    check(set(vec) == {"time", "v(in)", "v(out)", "i(v1)"}, "transient: all vectors")
    check(vec["time"]["values"][0] == 0 and abs(vec["time"]["values"][-1] - 5e-3) < 1e-12,
          "decimation keeps first and last point")
    check(abs(vec["v(out)"]["max"] - (1 - math.exp(-5))) < 1e-5, "max computed on every point")
    check(r["measurements"] and r["measurements"][0]["name"] == "trise"
          and abs(r["measurements"][0]["value"] - 2.197225e-3) < 1e-8, ".meas parsed")
    check(r["warnings"] == ["Warning: fake warning"], "warnings collected")
    check("log" not in r, "no log when all went well")

    r, err = c.call("simulate", {"netlist": rc, "vectors": ["out", "v1#branch", "nope"], "precision": 3})
    names = [v["name"] for v in r["plots"][0]["vectors"]]
    check(names == ["time", "v(out)", "i(v1)"], "vector selection (node name, #branch) keeps the scale")
    check(r["missing_vectors"] == ["nope"], "missing vectors reported")
    check(r["plots"][0]["vectors"][1]["values"][1] == float(f"{r['plots'][0]['vectors'][1]['values'][1]:.3g}"),
          "precision")

    r, err = c.call("simulate", {"netlist": rc + ".ac dec 10 10 1meg\n", "vectors": ["out"]})
    check(not err and [p["name"] for p in r["plots"]] == ["Transient Analysis", "AC Analysis"], "two plots in one rawfile")
    ac = r["plots"][1]
    freq, out = ac["vectors"]
    check(ac["complex"] and freq["values"][0] == 10, "AC scale returned as real numbers")
    check(abs(out["db"][-1] - 20 * math.log10(abs(1 / complex(1, 2 * math.pi * 1e6 * 1e-3)))) < 1e-3, "AC in dB")
    check(abs(out["phase_deg"][-1] + 90) < 0.1, "AC phase")
    r, _ = c.call("simulate", {"netlist": rc.replace(".tran 1u 5m", ".ac dec 10 10 1meg"),
                               "complex_format": "reim", "max_points": 5})
    check(len(r["plots"][0]["vectors"][1]["values"][0]) == 2, "complex_format reim")

    r, err = c.call("simulate", {"netlist": "* ASCIIRAW\n" + rc + ".ac dec 10 10 1meg\n"})
    check(not err and r["plots"][0]["points"] == 1001 and r["plots"][1]["points"] == 61, "ASCII rawfile")

    r, err = c.call("simulate", {"netlist": "* TRUNCATE\n" + rc})
    check(r["plots"][0]["points"] < 1001 and r["plots"][0]["points"] > 900, "truncated rawfile keeps the points read")

    r, err = c.call("simulate", {"netlist": "fails\nFAIL\n.tran 1 2\n"})
    check(err and not r["ok"] and "status 1" in r["error"] and "log" in r, "ngspice failure: error and log")
    check(any("unknown subckt" in e for e in r["errors"]), "errors collected")

    r, err = c.call("simulate", {"netlist": "slow\nSLEEP\n.tran 1 2\n", "timeout_s": 1})
    check(err and "killed" in r["error"], "timeout kills ngspice")

    r, err = c.call("simulate", {"netlist": "nothing\nR1 1 0 1k\n"})
    check(err and "no results" in r["error"], "netlist without analyses")

    r, err = c.call("simulate", {"netlist": "inc\n.include models/r.lib\n.tran 1u 5m\n",
                                 "files": {"models/r.lib": "R9 a 0 1k\n"}})
    check(not err, "extra files for .include")
    r, err = c.call("simulate", {"netlist": "x\n.tran 1 2\n", "files": {"../evil": "x"}})
    check(err and "invalid name" in r["error"], "file names cannot leave the working directory")

    for bad, what in [
        (".include /etc/passwd", "absolute .include outside the allowed directories"),
        (".lib ../../x.lib tt", ".lib escaping with .."),
        ("a1 %v(in) filesrc\n.model filesrc filesource (file=\"/etc/shadow\")", "file= outside"),
        (".control\nshell rm -rf /\n.endc", "shell"),
        (".control\nset unixcom\n.endc", "unixcom"),
        (".control\nwrite /tmp/x.raw v(out)\n.endc", "write outside"),
        (".control\nprint v(out) > /tmp/x.txt\n.endc", "redirection outside"),
        (".control\nsource ~/x\n.endc", "home directory"),
        (".control\ncodemodel /tmp/evil.cm\n.endc", "codemodel"),
        (".control\nset sourcepath = ( /etc )\n.endc", "set sourcepath"),
    ]:
        r, err = c.call("simulate", {"netlist": f"t\n{bad}\n.tran 1u 5m\n"})
        check(err and "refused" in r.get("error", ""), f"refused: {what}")
    for good, what in [
        (".control\nlet r = v(out)/v(in)\nif r > 0.5\necho big\nend\nwrite ctl.raw\n.endc", "control expressions and local write"),
        ("B1 x 0 V=v(out)/2", "division in a B source"),
    ]:
        r, err = c.call("simulate", {"netlist": f"t\n{good}\n.tran 1u 5m\n"})
        check(not err, f"accepted: {what}")

    r, err = c.call("simulate", {"netlist": "ctl\nR1 in out 1k\n.control\nrun\nwrite ctl.raw\nmeas tran vmax max v(out)\n.endc\n"})
    check(not err and r["mode"] == "control" and r["raw_files"] == ["ctl.raw"] and r["plots"][0]["points"] == 11,
          ".control block: rawfiles it writes are returned")
    check(r["measurements"][0]["name"] == "vmax" and r["measurements"][0]["details"].startswith("at="), "meas details")

    r, err = c.call("simulate_file", {"path": "client1/rc.cir", "save_raw": True, "max_points": 3})
    check(not err and r["plots"][0]["returned_points"] == 3, "simulate_file relative to a root")
    check(os.path.exists(os.path.join(root, "client1", "rc.raw")) and r["raw_file"].endswith("rc.raw"), "save_raw")
    r, err = c.call("simulate_file", {"path": os.path.join(work, "ngspice")})
    check(err and "outside the allowed roots" in r["error"], "simulate_file outside the roots")
    r, err = c.call("simulate_file", {"path": "client1/../../ngspice"})
    check(err, "simulate_file cannot escape with ..")
    c.close()

    c = Client([server, "--ngspice", wrapper])
    c.request("initialize", {"protocolVersion": "1999-01-01"})
    r, err = c.call("simulate_file", {"path": "x.cir"})
    check(err and "disabled" in r["error"], "simulate_file disabled without --root")
    c.close()

    proxy_tests(server, wrapper, work)


def proxy_tests(server, wrapper, work):
    """--proxy-config: the proxy's upload_dir (shared folder) is a root, followed live."""
    etc = os.path.join(work, "etc")
    shared = os.path.join(work, "srv", "files")
    other = os.path.join(work, "srv", "other")
    for d in (etc, os.path.join(shared, "deck", "sim"), os.path.join(shared, "deck", "lib"), other):
        os.makedirs(d, exist_ok=True)
    conf = os.path.join(etc, "mcp-proxy-server.json")

    def write_conf(upload_dir):
        with open(conf, "w") as f:
            f.write('{\n  // comments are allowed, as in the real file\n'
                    f'  "listen": {{ "port": 8765 }},\n  "upload_dir": "{upload_dir}"\n}}\n')

    with open(os.path.join(shared, "rc.cir"), "w") as f:
        f.write("rc\nR1 in out 1k\nC1 out 0 1u\nV1 in 0 1\n.tran 1u 5m\n")
    with open(os.path.join(shared, "deck", "lib", "parts.lib"), "w") as f:
        f.write("R9 a 0 1k\n")
    with open(os.path.join(shared, "deck", "sim", "ch1.cir"), "w") as f:
        f.write("ch1\n.include ../lib/parts.lib\n.tran 1u 5m\n")
    with open(os.path.join(other, "x.cir"), "w") as f:
        f.write("x\n.tran 1u 5m\n")

    write_conf("../srv/files")  # relative: resolved against the directory of the file
    c = Client([server, "--ngspice", wrapper, "--proxy-config", conf])
    c.request("initialize", {"protocolVersion": "2025-06-18"})
    info, _ = c.call("ngspice_info", {})
    check(info["roots"] == [os.path.realpath(shared)] and "roots_error" not in info,
          "proxy: upload_dir (relative, file with comments) is the root")
    r, err = c.call("simulate_file", {"path": "rc.cir"})
    check(not err and r["ok"], "proxy: rc.cir at the top of the shared folder")
    r, err = c.call("simulate_file", {"path": os.path.join(shared, "rc.cir")})
    check(not err, "proxy: absolute path in the shared folder")
    r, err = c.call("simulate_file", {"path": "deck/sim/ch1.cir"})
    check(not err and r["ok"], "proxy: deck including ../lib inside the shared folder")
    with open(os.path.join(shared, "deck", "sim", "ch2.cir"), "w") as f:
        f.write("ch2\n.include ../lib/parts.lib\n.control\ntran 1u 5m\nwrdata ../csv/raw/ch2.txt v(out)\n.endc\n")
    r, err = c.call("simulate_file", {"path": "deck/sim/ch2.cir"})
    out_txt = os.path.join(os.path.realpath(shared), "deck", "csv", "raw", "ch2.txt")
    check(not err and r.get("written_files") == [out_txt] and os.path.exists(out_txt),
          "proxy: wrdata to ../csv/raw creates the directory and lists the file")
    r, err = c.call("simulate", {"netlist": f"t\n.include {shared}/deck/lib/parts.lib\n.tran 1u 5m\n"})
    check(not err, "proxy: simulate may .include from the shared folder")
    r, err = c.call("simulate_file", {"path": "nope.cir"})
    check(err and "roots:" in r["error"], "proxy: missing file names the roots")

    write_conf(other)  # the proxy configuration changes while the server runs
    r, err = c.call("simulate_file", {"path": "x.cir"})
    check(not err, "proxy: a new upload_dir is followed without restart")
    r, err = c.call("simulate_file", {"path": os.path.join(shared, "rc.cir")})
    check(err and "outside" in r["error"], "proxy: the old upload_dir is no longer a root")

    os.remove(conf)
    r, err = c.call("simulate_file", {"path": "x.cir"})
    check(err and "proxy configuration" in r["error"], "proxy: unreadable configuration reported")
    c.close()


def real_tests(server, ngspice, work):
    print(f"-- real ngspice: {ngspice}")
    c = Client([server, "--ngspice", ngspice, "--root", work])
    c.request("initialize", {"protocolVersion": "2025-06-18"})
    info, err = c.call("ngspice_info", {})
    check(not err and "ngspice" in info["version"].lower(), "real: ngspice_info")

    rc = """rc low pass
V1 in 0 PULSE(0 1 0 1n 1n 10m 20m) AC 1
R1 in out 1k
C1 out 0 1u
.tran 10u 5m
.ac dec 10 1 1meg
.meas tran trise trig v(out) val=0.1 rise=1 targ v(out) val=0.9 rise=1
"""
    r, err = c.call("simulate", {"netlist": rc, "vectors": ["out"], "max_points": 50})
    check(not err and r["ok"], "real: simulate")
    plots = {p["name"]: p for p in r["plots"]}
    tran = plots.get("Transient Analysis")
    ac = plots.get("AC Analysis")
    check(tran is not None and ac is not None, "real: transient and AC plots")
    if tran and ac:
        out = tran["vectors"][1]
        check(out["name"] == "v(out)" and abs(out["last"] - (1 - math.exp(-5))) < 0.01, "real: RC step response")
        db = ac["vectors"][1]["db"]
        fr = ac["vectors"][0]["values"]
        i = min(range(len(fr)), key=lambda k: abs(fr[k] - 159.15))
        check(abs(db[0]) < 0.1 and -4 < db[i] < -2, "real: -3 dB near 159 Hz")
    m = {x["name"]: x["value"] for x in r["measurements"]}
    check("trise" in m and abs(m["trise"] - 2.197e-3) < 5e-5, "real: .meas trise = 2.2 tau")

    r, err = c.call("simulate", {"netlist": "op\nV1 a 0 10\nR1 a b 1k\nR2 b 0 3k\n.op\n"})
    vec = {v["name"]: v for v in r["plots"][0]["vectors"]} if r.get("plots") else {}
    check(not err and abs(vec.get("v(b)", {}).get("last", 0) - 7.5) < 1e-6, "real: .op divider")

    r, err = c.call("simulate", {"netlist": "bad\nX1 a b nosuchsubckt\n.tran 1u 1m\n"})
    check(err and not r["ok"] and r["errors"], "real: errors reported")

    r, err = c.call("simulate", {"netlist": rc.split(".tran")[0] +
                                 ".control\ntran 10u 5m\nwrite out.raw v(out)\nmeas tran vmax max v(out)\n.endc\n"})
    check(not err and r.get("raw_files") == ["out.raw"], "real: .control block with write")
    c.close()


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    server = os.path.abspath(sys.argv[1])
    work = tempfile.mkdtemp(prefix="ngspice-mcp-test.")
    try:
        fake_tests(server, work)
        closing_tests(server, work)
        ngspice = shutil.which("ngspice")
        if ngspice:
            real_tests(server, ngspice, work)
        else:
            print("-- ngspice not installed: real simulations skipped")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("FAILED: %d" % failures if failures else "all tests passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
