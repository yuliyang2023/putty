"""Local raw TCP fixtures shared by the packaged PuTTY smoke tests."""

import json
import os
import socket
import subprocess
import time


def eventually(probe, description, timeout=15):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = probe()
        if value:
            return value
        time.sleep(0.15)
    raise AssertionError(description)


def start_terminal(stack, executable, label):
    listener = stack.enter_context(socket.socket())
    listener.bind(("127.0.0.1", 0))
    listener.listen()
    listener.settimeout(15)
    env = dict(os.environ, PUTTY_MCP_CONFIRM_WRITES="0")
    process = subprocess.Popen([executable, "-raw", "-P", str(listener.getsockname()[1]),
                                "127.0.0.1"], env=env)

    def stop():
        if process.poll() is None:
            process.terminate()
            process.wait(timeout=10)

    stack.callback(stop)
    terminal = stack.enter_context(listener.accept()[0])
    terminal.sendall((label + "> ").encode("ascii"))
    return process, terminal


def call(executable, name, **arguments):
    request = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
               "params": {"name": name, "arguments": arguments}}
    proc = subprocess.run([executable], input=json.dumps(request) + "\n",
                          encoding="utf-8", capture_output=True, timeout=62, check=True)
    response = json.loads(proc.stdout)
    result = response["result"]
    if result.get("isError"):
        return {"error": result["content"][0]["text"]}
    return json.loads(result["content"][0]["text"])


def wait_for_sessions(mcp, labels):
    def discover():
        sessions = {}
        windows = call(mcp, "list_windows")["windows"]
        for window in windows:
            if window["state"] != "ready":
                continue
            session_id = window["session_id"]
            screen = call(mcp, "read_terminal_output", session_id=session_id).get("text", "")
            for label in labels:
                if label in screen:
                    sessions[label] = session_id
        print("Discovered windows:", len(windows), "Ready fixture sessions:", sorted(sessions), flush=True)
        if len(sessions) == len(labels):
            return sessions
        return None

    return eventually(discover, "Could not read both PuTTY fixture windows", timeout=25)


def assert_sent(terminal, command):
    terminal.settimeout(5)
    wire = b""
    while not wire.endswith(b"\r\n"):
        chunk = terminal.recv(4096)
        if not chunk:
            raise AssertionError("Fixture socket closed")
        wire += chunk
    assert wire == command.encode("ascii") + b"\r\n", wire
    assert_quiet(terminal)


def assert_quiet(terminal):
    terminal.settimeout(0.4)
    try:
        unexpected = terminal.recv(4096)
    except socket.timeout:
        return
    raise AssertionError("Unexpected terminal bytes: {!r}".format(unexpected))
