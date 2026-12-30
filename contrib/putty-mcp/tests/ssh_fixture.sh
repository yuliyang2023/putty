#!/bin/bash
# Run only in the disposable Linux build container.
set -euo pipefail

build=${1:?Pass the CMake build directory}
server=${2:?Pass the path to putty_mcp.py}
safe_binary=${3:-}
test -x "$build/putty"
test -x "$build/puttygen"
test -r "$server"
work=$(mktemp -d /tmp/putty-mcp-e2e.XXXXXXXX)
user=puttymcpfixture
cleanup() {
    if [ "${first:-0}" -gt 0 ]; then kill "$first" 2>/dev/null || true; fi
    if [ "${second:-0}" -gt 0 ]; then kill "$second" 2>/dev/null || true; fi
    if [ "${sshd_pid:-0}" -gt 0 ]; then kill "$sshd_pid" 2>/dev/null || true; fi
    if [ "${xvfb_pid:-0}" -gt 0 ]; then kill "$xvfb_pid" 2>/dev/null || true; fi
    if [ "${fixture_created:-0}" -eq 1 ]; then userdel -r "$user" >/dev/null 2>&1 || true; fi
    rm -rf -- "$work"
}
trap cleanup EXIT

export DISPLAY=:42 LC_ALL=C.UTF-8
Xvfb "$DISPLAY" -screen 0 1200x900x24 -nolisten tcp >"$work/xvfb.log" 2>&1 &
xvfb_pid=$!
for attempt in {1..50}; do
    if xdpyinfo >/dev/null 2>&1; then break; fi
    sleep 0.1
done
xdpyinfo >/dev/null

useradd -m -s /bin/sh -p '*NP*' "$user"
fixture_created=1
install -d -m 0755 -o root -g root /run/sshd
install -d -m 0700 -o "$user" -g "$user" "/home/$user/.ssh"
"$build/puttygen" -t ed25519 --new-passphrase /dev/null -o "$work/client.ppk"
"$build/puttygen" "$work/client.ppk" -L > "/home/$user/.ssh/authorized_keys"
chown "$user:$user" "/home/$user/.ssh/authorized_keys"
chmod 600 "/home/$user/.ssh/authorized_keys"
ssh-keygen -q -t ed25519 -N '' -f "$work/host"
fingerprint=$(ssh-keygen -lf "$work/host.pub" | cut -d ' ' -f 2)
/usr/sbin/sshd -D -e -f /dev/null \
    -o "HostKey=$work/host" -o "PidFile=$work/sshd.pid" \
    -o Port=40222 -o ListenAddress=127.0.0.1 \
    -o PasswordAuthentication=no -o ChallengeResponseAuthentication=no \
    -o UsePAM=no -o "AllowUsers=$user" >"$work/sshd.log" 2>&1 &
sshd_pid=$!
sleep 0.2
kill -0 "$sshd_pid" || { cat "$work/sshd.log" >&2; exit 1; }

printf '%s\n' 'echo FIXTURE_ONE_SCROLL; i=1; while [ "$i" -lt 55 ]; do echo "filler $i"; i=$((i+1)); done; echo "FIXTURE_ONE 中文"; exec /bin/sh -i' > "$work/one"
printf '%s\n' 'echo FIXTURE_TWO; exec /bin/sh -i' > "$work/two"
common=(-ssh -P 40222 -l "$user" -i "$work/client.ppk" -hostkey "$fingerprint" -t)
"$build/putty" "${common[@]}" -m "$work/one" 127.0.0.1 >"$work/one.log" 2>&1 &
first=$!
if [ -n "$safe_binary" ]; then
    test -x "$safe_binary"
    PUTTY_MCP_CONFIRM_WRITES=0 "$safe_binary" "${common[@]}" -m "$work/two" 127.0.0.1 >"$work/two.log" 2>&1 &
else
    PUTTY_MCP_CONFIRM_WRITES=1 "$build/putty" "${common[@]}" -m "$work/two" 127.0.0.1 >"$work/two.log" 2>&1 &
fi
second=$!

python3 - "$work" "$server" <<'PY'
import json
import pathlib
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

work = pathlib.Path(sys.argv[1])
server = [sys.executable, sys.argv[2]]


def rpc(method, params=None):
    request = {"jsonrpc": "2.0", "id": 1, "method": method, "params": params or {}}
    run = subprocess.run(server, input=json.dumps(request) + "\n", text=True,
                         stdout=subprocess.PIPE, check=True, timeout=55)
    response = json.loads(run.stdout)
    assert "result" in response, response
    return response["result"]


def call(name, **args):
    result = rpc("tools/call", {"name": name, "arguments": args})
    text = result["content"][0]["text"]
    return text if result.get("isError") else json.loads(text)


def read(session, lines=100, scrollback=True):
    return call("read_terminal_output", session_id=session, linesOfOutput=lines,
                include_scrollback=scrollback)


def wait_for(probe, label, seconds=9):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        value = probe()
        if value:
            return value
        time.sleep(0.15)
    raise AssertionError(label)


def discover():
    windows = call("list_windows")["windows"]
    found = {}
    for window in windows:
        if window["state"] != "ready":
            continue
        session = window["session_id"]
        output = read(session)
        if isinstance(output, dict):
            for key in ("ONE", "TWO"):
                if "FIXTURE_" + key in output["text"]:
                    found[key] = session
    return found if len(found) == 2 else None


def dialog_id():
    result = subprocess.run(["xdotool", "search", "--onlyvisible", "--name",
                             "^Allow PuTTY MCP command[?]$"],
                            stdout=subprocess.PIPE, text=True)
    return result.stdout.strip()


def choose(key):
    dialog = wait_for(dialog_id, "approval dialog did not open")
    subprocess.run(["xdotool", "windowfocus", "--sync", dialog], check=True)
    subprocess.run(["xdotool", "key", key], check=True)


try:
    init = rpc("initialize", {"protocolVersion": "2025-06-18"})
    assert init["protocolVersion"] == "2025-06-18"
    assert {item["name"] for item in rpc("tools/list")["tools"]} == {
        "list_windows", "read_terminal_output", "write_to_terminal"
    }
    ids = wait_for(discover, "two distinct PuTTY SSH windows were not ready")
    one, two = ids["ONE"], ids["TWO"]
    assert one != two
    assert "FIXTURE_ONE 中文" in read(one)["text"]
    assert "FIXTURE_ONE_SCROLL" in read(one)["text"]
    assert "FIXTURE_ONE_SCROLL" not in read(one, scrollback=False)["text"]
    assert "FIXTURE_ONE" not in read(two)["text"]
    print("PASS: MCP handshake, two SSH windows, UTF-8, screen and scrollback.")

    reply = call("write_to_terminal", session_id=one,
                 command="printf 'AUTO_%s\\n' MARKER", timeout_s=4)
    assert reply["sent"] and reply["output_state"] == "changed", reply
    assert read(one)["text"].splitlines().count("AUTO_MARKER") == 1
    assert "AUTO_MARKER" not in read(two)["text"]
    assert not dialog_id()
    print("PASS: default direct delivery sent once without opening a dialog.", flush=True)

    with ThreadPoolExecutor(max_workers=1) as pool:
        denied = pool.submit(call, "write_to_terminal", session_id=two,
                             command="echo DENIED_MARKER", wait=False)
        choose("Escape")
        assert "declined" in denied.result(timeout=5)
        assert "DENIED_MARKER" not in read(two)["text"]

        allowed = pool.submit(call, "write_to_terminal", session_id=two,
                              command="printf 'APPROVED_%s\\n' MARKER", timeout_s=5)
        wait_for(dialog_id, "second approval dialog did not open")
        assert "APPROVED_MARKER" not in read(two)["text"]
        choose("alt+s")
        reply = allowed.result(timeout=8)
        assert reply["sent"] and reply["output_state"] == "changed", reply
        output = read(two)["text"]
        assert output.splitlines().count("APPROVED_MARKER") == 1, output
        assert "APPROVED_MARKER" not in read(one)["text"]

    rejection = call("write_to_terminal", session_id=one, command="echo one\necho two", wait=False)
    assert isinstance(rejection, str) and "one non-empty" in rejection
    print("PASS: user rejection, approved single delivery, no cross-window write and multiline rejection.", flush=True)

    with ThreadPoolExecutor(max_workers=1) as pool:
        expired = pool.submit(call, "write_to_terminal", session_id=two,
                              command="echo EXPIRED_MARKER", wait=False)
        wait_for(dialog_id, "timeout approval dialog did not open")
        assert "timed out" in expired.result(timeout=50)
        assert "EXPIRED_MARKER" not in read(two)["text"]
        assert not dialog_id()
    print("PASS: unattended approval expired and sent no input.")
except Exception:
    for name in ("sshd.log", "one.log", "two.log"):
        print(name + ":", (work / name).read_text(errors="replace")[-2500:], file=sys.stderr)
    raise
PY
