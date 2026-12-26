#!/usr/bin/env python3
"""Integration test for the Lua debugger (DAP server) embedded in the core.

Runs the core in a headless libretro frontend, attaches over TCP and goes
through breakpoints, stepping, variables, evaluation, logpoints, error stops
and termination.

    python3 tests/dap/test_dap.py --core ./lutro_libretro.so --headless ./headless

Build the core with `make WANT_DAP=1` and the frontend with `make -C tests/dap`.
"""

import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
GAME = os.path.join(HERE, "game")
MAIN = os.path.join(GAME, "main.lua")
UTIL = os.path.join(GAME, "util.lua")
WORKER = os.path.join(GAME, "worker.lua")


class Client:
    def __init__(self, port, timeout=10.0):
        deadline = time.time() + timeout
        while True:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=1)
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.1)
        self.sock.settimeout(timeout)
        self.buf = b""
        self.seq = 0
        self.events = []

    def send(self, command, arguments=None):
        self.seq += 1
        msg = {"seq": self.seq, "type": "request", "command": command}
        if arguments is not None:
            msg["arguments"] = arguments
        body = json.dumps(msg).encode()
        self.sock.sendall(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        return self.seq

    def read(self):
        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("connection closed")
            self.buf += chunk
        header, rest = self.buf.split(b"\r\n\r\n", 1)
        length = int(header.split(b":")[1])
        while len(rest) < length:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("connection closed")
            rest += chunk
        self.buf = rest[length:]
        return json.loads(rest[:length])

    def request(self, command, arguments=None, ok=True):
        seq = self.send(command, arguments)
        while True:
            msg = self.read()
            if msg["type"] == "event":
                self.events.append(msg)
                continue
            if msg["type"] == "response" and msg["request_seq"] == seq:
                if ok:
                    assert msg["success"], "%s failed: %s" % (command, msg.get("message"))
                return msg

    def wait_event(self, name):
        for i, ev in enumerate(self.events):
            if ev["event"] == name:
                return self.events.pop(i)
        while True:
            msg = self.read()
            if msg["type"] == "event":
                if msg["event"] == name:
                    return msg
                self.events.append(msg)

    def output(self):
        return "".join(e["body"]["output"] for e in self.events if e["event"] == "output")


def top_frame(c):
    frames = c.request("stackTrace", {"threadId": 1})["body"]["stackFrames"]
    return frames[0], frames


def variables(c, ref):
    return {v["name"]: v for v in c.request("variables", {"variablesReference": ref})["body"]["variables"]}


def scopes(c, frame_id):
    return {s["name"]: s for s in c.request("scopes", {"frameId": frame_id})["body"]["scopes"]}


def check(cond, what):
    if not cond:
        raise AssertionError(what)
    print("ok -", what)


def launch(core, headless, port, content=GAME):
    env = dict(os.environ, LUTRO_DAP="wait", LUTRO_DAP_PORT=str(port))
    return subprocess.Popen([headless, core, content], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


def finish(proc, c):
    try:
        c.request("disconnect", {"terminateDebuggee": True})
        proc.wait(timeout=10)
        check(proc.returncode == 0, "game exits after disconnect with terminateDebuggee")
    finally:
        if proc.poll() is None:
            proc.kill()
        log = proc.stdout.read().decode(errors="replace")
        if os.environ.get("VERBOSE"):
            print(log)


def start_session(core, headless, port, content=GAME, attach=None, breakpoints=None):
    proc = launch(core, headless, port, content)
    c = Client(port)
    c.request("initialize", {"adapterID": "lutro", "linesStartAt1": True})
    c.wait_event("initialized")
    c.request("attach", attach or {})
    ids = {}
    for path, bps in (breakpoints or {}).items():
        ids[path] = c.request("setBreakpoints", {"source": {"path": path}, "breakpoints": bps})["body"]["breakpoints"]
    c.request("setExceptionBreakpoints", {"filters": []})
    c.request("configurationDone")
    return proc, c, ids


def run(core, headless, port):
    proc = launch(core, headless, port)
    try:
        c = Client(port)
        caps = c.request("initialize", {"adapterID": "lutro", "linesStartAt1": True})["body"]
        check(caps["supportsConditionalBreakpoints"] and caps["supportsLogPoints"], "initialize capabilities")
        c.wait_event("initialized")

        c.request("attach", {"stopOnEntry": True})
        bps = c.request("setBreakpoints", {"source": {"path": MAIN}, "breakpoints": [{"line": 17}]})["body"]["breakpoints"]
        check(bps[0]["verified"] and bps[0]["line"] == 17, "breakpoint set in main.lua")
        c.request("setExceptionBreakpoints", {"filters": ["error"]})
        c.request("configurationDone")

        # stopOnEntry stops on the first line of conf.lua (the first game file to run)
        ev = c.wait_event("stopped")
        check(ev["body"]["reason"] == "entry", "stopped on entry")
        frame, _ = top_frame(c)
        check(frame["source"]["path"].endswith("conf.lua"), "entry frame is in conf.lua")
        c.request("continue", {"threadId": 1})

        # breakpoint inside lutro.update
        ev = c.wait_event("stopped")
        check(ev["body"]["reason"] == "breakpoint" and ev["body"]["hitBreakpointIds"] == [bps[0]["id"]], "hit breakpoint")
        frame, frames = top_frame(c)
        check(frame["line"] == 17 and os.path.realpath(frame["source"]["path"]) == os.path.realpath(MAIN), "top frame is main.lua:17")
        check(frame["name"] == "lutro.update", "frame name is lutro.update")

        sc = scopes(c, frame["id"])
        local = variables(c, sc["Locals"]["variablesReference"])
        check("dt" in local and local["dt"]["type"] == "number", "local dt is visible")
        ups = variables(c, sc["Upvalues"]["variablesReference"])
        check(ups["counter"]["value"] == "1", "upvalue counter == 1")
        player = ups["player"]
        check(player["type"] == "table" and player["variablesReference"] > 0, "upvalue player is an expandable table")
        fields = variables(c, player["variablesReference"])
        check(fields["name"]["value"] == '"hero"', "player.name shows as a quoted string")
        check(fields["pos"]["evaluateName"] == "player.pos", "evaluateName of nested table")
        items = variables(c, fields["items"]["variablesReference"])
        check(items["[1]"]["value"] == '"sword"' and items["[1]"]["evaluateName"] == "player.items[1]", "array items")
        glob = variables(c, sc["Globals"]["variablesReference"])
        check("lutro" in glob and "print" in glob, "globals listed")

        r = c.request("evaluate", {"expression": "counter * 10 + #player.items", "frameId": frame["id"], "context": "watch"})["body"]
        check(r["result"] == "12", "evaluate expression with upvalues")
        r = c.request("evaluate", {"expression": "nosuch.field", "frameId": frame["id"], "context": "watch"}, ok=False)
        check(not r["success"] and "nosuch" in r["message"], "evaluate error is reported")

        # assignment from the REPL writes back to the upvalue
        c.request("evaluate", {"expression": "counter = 3", "frameId": frame["id"], "context": "repl"})
        r = c.request("setVariable", {"variablesReference": sc["Upvalues"]["variablesReference"], "name": "counter", "value": "counter + 1"})["body"]
        check(r["value"] == "4", "setVariable on an upvalue")

        # step over line 17 -> 18
        c.request("next", {"threadId": 1})
        c.wait_event("stopped")
        frame, _ = top_frame(c)
        check(frame["line"] == 18, "next stops on line 18")
        sc = scopes(c, frame["id"])
        check(variables(c, sc["Locals"]["variablesReference"])["doubled"]["value"] == "8", "doubled == add(4, 4)")

        # step into util.clamp (another file)
        c.request("stepIn", {"threadId": 1})
        c.wait_event("stopped")
        frame, frames = top_frame(c)
        check(os.path.realpath(frame["source"]["path"]) == os.path.realpath(UTIL), "stepIn enters util.lua")
        check(len(frames) >= 2 and frames[1]["line"] == 18, "caller frame is main.lua:18")
        r = c.request("evaluate", {"expression": "v, lo, hi", "frameId": frame["id"], "context": "repl"})["body"]
        check(r["result"] == "8, 0, 100", "multiple results joined")

        # step out back into update
        c.request("stepOut", {"threadId": 1})
        c.wait_event("stopped")
        frame, _ = top_frame(c)
        check(frame["source"]["path"].endswith("main.lua") and frame["line"] in (18, 19), "stepOut returns to main.lua")

        # replace the breakpoint with a logpoint and a conditional breakpoint
        bps = c.request("setBreakpoints", {"source": {"path": MAIN}, "breakpoints": [
            {"line": 17, "logMessage": "tick {counter} {{literal}}"},
            {"line": 18, "condition": "counter == 6"},
        ]})["body"]["breakpoints"]
        c.request("continue", {"threadId": 1})
        ev = c.wait_event("stopped")
        frame, _ = top_frame(c)
        sc = scopes(c, frame["id"])
        check(ev["body"]["reason"] == "breakpoint" and frame["line"] == 18, "conditional breakpoint hit")
        check(variables(c, sc["Upvalues"]["variablesReference"])["counter"]["value"] == "6", "condition counter == 6 held")
        out = c.output()
        check("tick 5 {literal}" in out and "tick 6 {literal}" in out, "logpoint output")
        check("game loaded" in out, "print() reaches the debug console")

        # clear breakpoints; the error at counter == 8 stops as an exception
        c.request("setBreakpoints", {"source": {"path": MAIN}, "breakpoints": []})
        c.request("continue", {"threadId": 1})
        ev = c.wait_event("stopped")
        check(ev["body"]["reason"] == "exception" and "boom at 8" in ev["body"]["text"], "stopped on Lua error")
        frame, _ = top_frame(c)
        check(frame["line"] == 20, "exception frame is the error() line")
        info = c.request("exceptionInfo", {"threadId": 1})["body"]
        check("boom at 8" in info["description"], "exceptionInfo")

        # pause while running
        c.request("continue", {"threadId": 1})
        time.sleep(0.2)
        c.request("pause", {"threadId": 1})
        ev = c.wait_event("stopped")
        check(ev["body"]["reason"] == "pause", "pause while running")
        c.request("continue", {"threadId": 1})

        # evaluate while running uses the global environment
        r = c.request("evaluate", {"expression": "type(lutro.update)", "context": "repl"})["body"]
        check(r["result"] == '"function"', "evaluate while running")

        finish(proc, c)
    except BaseException:
        if proc.poll() is None:
            proc.kill()
        raise


def run_coroutines(core, headless, port):
    proc, c, ids = start_session(core, headless, port, breakpoints={WORKER: [{"line": 11}]})
    try:
        ev = c.wait_event("stopped")
        frame, _ = top_frame(c)
        check(frame["line"] == 11 and frame["source"]["path"].endswith("worker.lua"), "hit breakpoint before resume()")

        # stepping over resume() must not stop inside the coroutine body
        c.request("next", {"threadId": 1})
        c.wait_event("stopped")
        frame, _ = top_frame(c)
        check(frame["line"] == 12 and frame["source"]["path"].endswith("worker.lua"), "next steps over coroutine.resume")

        sc = scopes(c, frame["id"])
        c.request("setVariable", {"variablesReference": sc["Locals"]["variablesReference"], "name": "n", "value": "42"})
        r = c.request("evaluate", {"expression": "n", "frameId": frame["id"], "context": "watch"})["body"]
        check(r["result"] == "42", "setVariable on a local")

        # breakpoint inside the coroutine, every third hit
        c.request("setBreakpoints", {"source": {"path": WORKER}, "breakpoints": [{"line": 5, "hitCondition": "%3"}]})
        c.request("continue", {"threadId": 1})
        c.wait_event("stopped")
        frame, frames = top_frame(c)
        check(frame["line"] == 5, "stopped inside the coroutine")
        t1 = int(c.request("evaluate", {"expression": "worker.ticks", "frameId": frame["id"], "context": "watch"})["body"]["result"])
        c.request("continue", {"threadId": 1})
        c.wait_event("stopped")
        frame, _ = top_frame(c)
        t2 = int(c.request("evaluate", {"expression": "worker.ticks", "frameId": frame["id"], "context": "watch"})["body"]["result"])
        check(t2 - t1 == 3, "hitCondition %%3 (ticks %d -> %d)" % (t1, t2))

        # set a table field through the variables view
        sc = scopes(c, frame["id"])
        worker = variables(c, sc["Upvalues"]["variablesReference"])["worker"]
        r = c.request("setVariable", {"variablesReference": worker["variablesReference"], "name": "ticks", "value": "100"})["body"]
        check(r["value"] == "100", "setVariable on a table field")
        r = c.request("evaluate", {"expression": "worker.ticks", "frameId": frame["id"], "context": "watch"})["body"]
        check(r["result"] == "100", "table field updated")

        # step over yield(): leaves the coroutine and stops back in worker.step
        c.request("setBreakpoints", {"source": {"path": WORKER}, "breakpoints": []})
        c.request("next", {"threadId": 1})
        c.wait_event("stopped")
        frame, _ = top_frame(c)
        check(frame["line"] == 6, "next inside the coroutine")
        c.request("next", {"threadId": 1})
        c.wait_event("stopped")
        frame, _ = top_frame(c)
        check(frame["line"] == 12, "next over yield() returns to the resumer")
        finish(proc, c)
    except BaseException:
        if proc.poll() is None:
            proc.kill()
        raise


def run_string_chunks(core, headless, port):
    proc, c, _ = start_session(core, headless, port, breakpoints={MAIN: [{"line": 26}]})
    try:
        c.wait_event("stopped")
        c.request("setBreakpoints", {"source": {"path": MAIN}, "breakpoints": []})
        c.request("stepIn", {"threadId": 1})
        c.wait_event("stopped")
        frame, _ = top_frame(c)
        src = frame["source"]
        check(src.get("sourceReference", 0) > 0 and "path" not in src, "code from loadstring is served by reference")
        content = c.request("source", {"sourceReference": src["sourceReference"]})["body"]["content"]
        check("return x * 2" in content, "source request returns the loadstring code")
        c.request("setBreakpoints", {"source": {"sourceReference": src["sourceReference"]}, "breakpoints": [{"line": 2}]})
        c.request("continue", {"threadId": 1})
        ev = c.wait_event("stopped")
        frame, _ = top_frame(c)
        check(ev["body"]["reason"] == "breakpoint" and frame["line"] == 2 and frame["source"].get("sourceReference") == src["sourceReference"],
              "breakpoint set by sourceReference")
        finish(proc, c)
    except BaseException:
        if proc.poll() is None:
            proc.kill()
        raise


def run_archive(core, headless, port):
    tmp = tempfile.mkdtemp()
    try:
        archive = os.path.join(tmp, "game.lutro")
        with zipfile.ZipFile(archive, "w") as z:
            for name in os.listdir(GAME):
                z.write(os.path.join(GAME, name), name)

        probe = subprocess.run([headless, core, archive, "1"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if probe.returncode != 0:
            print("skip - the core cannot load archives in this frontend:", probe.stdout.decode(errors="replace").strip())
            return

        proc, c, _ = start_session(core, headless, port, content=archive, breakpoints={MAIN: [{"line": 17}]})
        try:
            c.wait_event("stopped")
            frame, _ = top_frame(c)
            src = frame["source"]
            check(frame["line"] == 17 and "path" not in src and src.get("sourceReference", 0) > 0,
                  "archive frames are served by reference")
            content = c.request("source", {"sourceReference": src["sourceReference"]})["body"]["content"]
            check("function lutro.update" in content, "source request returns the file from the archive")

            c.request("setBreakpoints", {"source": {"path": MAIN}, "breakpoints": []})
            c.request("setBreakpoints", {"source": {"sourceReference": src["sourceReference"]}, "breakpoints": [{"line": 18}]})
            c.request("continue", {"threadId": 1})
            c.wait_event("stopped")
            frame, _ = top_frame(c)
            check(frame["line"] == 18, "breakpoint set by sourceReference")
            finish(proc, c)
        except BaseException:
            if proc.poll() is None:
                proc.kill()
            raise
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--core", required=True)
    ap.add_argument("--headless", required=True)
    ap.add_argument("--port", type=int, default=47110)
    args = ap.parse_args()
    core, headless = os.path.abspath(args.core), os.path.abspath(args.headless)
    run(core, headless, args.port)
    run_coroutines(core, headless, args.port + 1)
    run_string_chunks(core, headless, args.port + 2)
    run_archive(core, headless, args.port + 3)
    print("all debugger tests passed")


if __name__ == "__main__":
    try:
        main()
    except AssertionError as e:
        print("FAIL -", e)
        sys.exit(1)
