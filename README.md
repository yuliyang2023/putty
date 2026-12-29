# PuTTY with a local MCP API

This branch is based on PuTTY 0.85. The optional Linux GTK 3 build adds a local API to the PuTTY window. The Python `putty-mcp` process exposes it over MCP stdio. See [the upstream README](README) for the standard PuTTY build and [LICENCE](LICENCE) for licensing.

## Build and install on Linux

Install a C compiler, Make, CMake 3.13 or newer, pkg-config, GTK 3 development headers and Python 3.7 or newer. On Debian or UOS with a configured package mirror:

```sh
sudo apt-get install gcc libc6-dev make cmake pkg-config libgtk-3-dev python3
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DPUTTY_GTK_VERSION=3 -DPUTTY_MCP_API=ON
cmake --build build --target putty --parallel 4
sudo install -m 0755 build/putty /usr/local/bin/putty-api
sudo install -m 0755 contrib/putty-mcp/putty_mcp.py /usr/local/bin/putty-mcp
```

Use a Linux build environment with glibc 2.28 if the executable will run on UOS 20. The GitHub Actions workflow builds the Linux amd64 artifact on Debian 10 for that target.

## Connect Codeg's DeepSeek Harness

In Codeg, open **Harness Engineering → MCP Servers → Add by hand**. Add the following stdio server and assign it to **DeepSeek Harness**. You can also merge the same entry into the Codeg service user's `~/.dsh/mcp.json`:

```json
{
  "mcpServers": {
    "putty-mcp": {
      "type": "stdio",
      "command": "/usr/local/bin/putty-mcp",
      "args": []
    }
  }
}
```

Run DeepSeek Harness and `putty-api` as the same Linux user. In the bastion portal, set the PuTTY executable path to `/usr/local/bin/putty-api`. Open a new PuTTY session, then open or reconnect a DeepSeek Harness conversation in Codeg and run `/mcp`. The MCP endpoint uses a private Unix socket and does not listen on TCP.

| Tool | Behavior |
| --- | --- |
| `list_windows` | Lists API-enabled PuTTY windows and their session IDs. |
| `read_terminal_output` | Reads recent screen text and optional scrollback from one session. |
| `write_to_terminal` | Sends one line to the specified session and can wait for output to change. |

By default, writes go directly to the selected terminal. To require a dialog before each write, launch PuTTY with `PUTTY_MCP_CONFIRM_WRITES=1`. Waiting for output is independent of whether the remote command has finished.

## Build on GitHub

The workflow runs on pushes to `putty-mcp`. When the workflow is also present on the repository's default branch, the following command can dispatch a build on `putty-mcp`:

```sh
gh workflow run build-putty-mcp.yml --ref putty-mcp
```

You can rerun a completed build from any branch that already has a workflow run:

```sh
gh run rerun <run-id>
gh run watch <run-id> --exit-status
gh run download <run-id> -n putty-mcp-linux-amd64
```

The artifact contains a tarball and a SHA-256 checksum. The tarball contains `putty-api`, `putty-mcp`, this README and the licence.
