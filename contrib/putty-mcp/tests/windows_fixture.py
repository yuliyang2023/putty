"""Exercise the packaged Windows executables against local raw PuTTY sessions."""

import ctypes
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from ctypes import wintypes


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


def approval_dialog(pid):
    user = ctypes.WinDLL("user32", use_last_error=True)
    user.FindWindowW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR]
    user.FindWindowW.restype = wintypes.HWND
    user.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user.GetWindowThreadProcessId.restype = wintypes.DWORD
    user.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    user.PostMessageW.restype = wintypes.BOOL

    def find():
        dialog = user.FindWindowW(None, "Allow PuTTY MCP command?")
        if dialog:
            owner = wintypes.DWORD()
            user.GetWindowThreadProcessId(dialog, ctypes.byref(owner))
            if owner.value == pid:
                return dialog
        return None

    dialog = eventually(find, "The safe PuTTY window did not show an approval dialog")

    def choose(control):
        if not user.PostMessageW(dialog, 0x0111, control, 0):  # WM_COMMAND
            raise ctypes.WinError(ctypes.get_last_error())

    return choose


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


def main(package):
    mcp = package / "putty-mcp.exe"
    with ExitStack() as stack:
        _, direct = start_terminal(stack, package / "putty-api.exe", "DIRECT_FIXTURE")
        safe_process, safe = start_terminal(stack, package / "putty-api-safe.exe", "SAFE_FIXTURE")
        sessions = wait_for_sessions(mcp, ("DIRECT_FIXTURE", "SAFE_FIXTURE"))
        direct_id, safe_id = sessions["DIRECT_FIXTURE"], sessions["SAFE_FIXTURE"]
        assert direct_id != safe_id and len(set(sessions.values())) == 2, sessions

        def write(session, command):
            return call(mcp, "write_to_terminal", session_id=session, command=command, wait=False)

        assert write(direct_id, "direct-once").get("sent")
        assert_sent(direct, "direct-once")
        assert_quiet(safe)
        print("Direct write reached only the selected window", flush=True)

        with ThreadPoolExecutor(max_workers=1) as jobs:
            pending = jobs.submit(write, safe_id, "approved-once")
            approve = approval_dialog(safe_process.pid)
            assert_quiet(safe)
            approve(6)  # IDYES
            assert pending.result().get("sent")
            assert_sent(safe, "approved-once")
            assert_quiet(direct)
            print("Safe write reached the selected window once after approval", flush=True)

            pending = jobs.submit(write, safe_id, "declined-never")
            approval_dialog(safe_process.pid)(2)  # IDCANCEL
            result = pending.result()
            assert "declined" in result.get("error", ""), result
            assert_quiet(safe)

            pending = jobs.submit(write, safe_id, "changed-never")
            approve = approval_dialog(safe_process.pid)
            safe.sendall(b"\r\nUPDATED_FIXTURE> ")
            eventually(lambda: "UPDATED_FIXTURE" in call(
                mcp, "read_terminal_output", session_id=safe_id).get("text", ""),
                "Could not read new terminal output while approval was pending")
            approve(6)
            result = pending.result()
            assert "contents changed" in result.get("error", ""), result
            assert_quiet(safe)

            pending = jobs.submit(write, safe_id, "expired-never")
            approval_dialog(safe_process.pid)
            result = pending.result()
            assert "timed out" in result.get("error", ""), result
            assert_quiet(safe)
            assert_quiet(direct)
            print("Declined, expired and stale approvals sent no terminal input", flush=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
