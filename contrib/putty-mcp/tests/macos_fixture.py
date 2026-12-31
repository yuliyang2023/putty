"""Exercise both macOS PuTTY binaries with the packaged MCP server."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from pathlib import Path
import sys

from raw_fixture import assert_quiet, assert_sent, call, start_terminal, wait_for_sessions


def main(package):
    mcp = package / "putty-mcp"
    with ExitStack() as stack:
        _, direct = start_terminal(stack, package / "putty-api", "DIRECT_FIXTURE")
        _, safe = start_terminal(stack, package / "putty-api-safe", "SAFE_FIXTURE")
        sessions = wait_for_sessions(mcp, ("DIRECT_FIXTURE", "SAFE_FIXTURE"))
        direct_id, safe_id = sessions["DIRECT_FIXTURE"], sessions["SAFE_FIXTURE"]
        assert direct_id != safe_id, sessions

        def write(session, command):
            return call(mcp, "write_to_terminal", session_id=session, command=command, wait=False)

        result = write(direct_id, "direct-once")
        assert result.get("sent"), result
        assert_sent(direct, "direct-once")
        assert_quiet(safe)
        print("Direct write reached only the selected window", flush=True)

        with ThreadPoolExecutor(max_workers=1) as pool:
            pending = pool.submit(write, safe_id, "expired-never")
            assert_quiet(safe)
            result = pending.result()
        assert "timed out" in result.get("error", ""), result
        assert_quiet(safe)
        assert_quiet(direct)
        print("The confirmation-required client sent nothing on timeout", flush=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
