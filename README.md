# PuTTY with a local MCP API

This branch is based on PuTTY 0.85. The optional GTK 3 builds on Linux and macOS, and the Windows x86-64 build, add a local API to the PuTTY window. The Python `putty-mcp` process exposes it over MCP stdio. See [the upstream README](README) for the standard PuTTY build and [LICENCE](LICENCE) for licensing.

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

## Build the confirmation-required client

Use a separate build directory for the client that requires desktop approval for each MCP write:

```sh
cmake -S . -B build-safe -DCMAKE_BUILD_TYPE=Release \
  -DPUTTY_GTK_VERSION=3 -DPUTTY_MCP_REQUIRE_CONFIRMATION=ON
cmake --build build-safe --target putty --parallel 4
sudo install -m 0755 build-safe/putty-api-safe /usr/local/bin/putty-api-safe
```

Set the bastion's PuTTY executable path to `/usr/local/bin/putty-api-safe` to use it in new windows. Writes require approval in the selected window and expire after 40 seconds. Rejection or expiration sends nothing. The same Python MCP server supports both clients.

## Build and install on Windows x86-64

The GitHub Actions artifact includes three standalone executables. Extract them into a directory such as `C:\Tools\putty-mcp`. Set the bastion portal's PuTTY executable path to `C:\Tools\putty-mcp\putty-api-safe.exe` to require desktop approval for each MCP write. Rejection or expiration after 40 seconds sends nothing. Choose `putty-api.exe` when direct writes are intended.

Use Visual Studio 2022 with the Desktop development with C++ workload, CMake and 64-bit Python to build locally:

```powershell
cmake -S . -B build-win-api -G "Visual Studio 17 2022" -A x64 -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DPUTTY_MCP_API=ON
cmake --build build-win-api --config Release --target putty --parallel 4
cmake -S . -B build-win-safe -G "Visual Studio 17 2022" -A x64 -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DPUTTY_MCP_REQUIRE_CONFIRMATION=ON
cmake --build build-win-safe --config Release --target putty --parallel 4
python -m pip install pyinstaller==6.16.0
python -m PyInstaller --onefile --console --name putty-mcp contrib/putty-mcp/putty_mcp.py
```

The client executables are under each build directory's `Release` folder. The MCP server is `dist/putty-mcp.exe` and runs without a Python installation.

## Build and install on macOS

Use the `x86_64` package for Intel Macs or the `arm64` package for Apple Silicon. The workflow tests both architectures on macOS 15. The terminal executables load GTK 3 from the adjacent Conda environment. The MCP executable bundles Python.

With [Miniforge](https://github.com/conda-forge/miniforge) installed, extract the archive and install the three executables into the Conda environment:

```sh
conda create -n putty-mcp --override-channels -c conda-forge 'gtk3=3.24'
conda activate putty-mcp
tar -xzf putty-mcp-macos-"$(uname -m)".tar.gz
install -m 755 putty-api putty-api-safe putty-mcp "$CONDA_PREFIX/bin/"
"$CONDA_PREFIX/bin/putty-api-safe"
```

Run the clients in a logged-in macOS desktop session. The safe client opens a confirmation dialog before sending a command to the selected window. A rejection or 40-second timeout sends nothing.

To build on the target Mac, install the Xcode Command Line Tools, CMake, pkgconf and GTK 3. Use a Python environment that matches the target architecture for PyInstaller.

```sh
brew install cmake pkgconf gtk+3
cmake -S . -B build-mac-api -DCMAKE_BUILD_TYPE=Release \
  -DPUTTY_GTK_VERSION=3 -DPUTTY_MCP_API=ON
cmake --build build-mac-api --target putty --parallel 4
cmake -S . -B build-mac-safe -DCMAKE_BUILD_TYPE=Release \
  -DPUTTY_GTK_VERSION=3 -DPUTTY_MCP_REQUIRE_CONFIRMATION=ON
cmake --build build-mac-safe --target putty --parallel 4
python -m pip install pyinstaller==6.16.0
python -m PyInstaller --onefile --console --name putty-mcp contrib/putty-mcp/putty_mcp.py
```

The outputs are `build-mac-api/putty-api`, `build-mac-safe/putty-api-safe` and `dist/putty-mcp`. Use the absolute path to the installed `putty-mcp` in the Codeg or DeepSeek Harness stdio configuration.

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

On Windows, use `"command": "C:\\Tools\\putty-mcp\\putty-mcp.exe"` in JSON. In the Codeg application's command field, enter the ordinary Windows path with single backslashes.

Run DeepSeek Harness and PuTTY on the same machine under the same OS user. In the bastion portal, select the installed PuTTY client executable, then open a new PuTTY session. Open or reconnect a DeepSeek Harness conversation in Codeg and run `/mcp`. The endpoint uses a private Unix socket on Linux and macOS and a local, same-user named pipe on Windows.

| Tool | Behavior |
| --- | --- |
| `list_windows` | Lists API-enabled PuTTY windows and their session IDs. |
| `read_terminal_output` | Reads recent screen text and optional scrollback from one session. |
| `write_to_terminal` | Sends one line to the specified session and can wait for output to change. |

By default, writes go directly to the selected terminal. To require a dialog before each write, launch PuTTY with `PUTTY_MCP_CONFIRM_WRITES=1`. Waiting for output is independent of whether the remote command has finished.

## Build on GitHub

The workflow runs on pushes to `putty-mcp`. Once GitHub has registered the workflow, you can also dispatch a build manually:

```sh
gh workflow run build-putty-mcp.yml --ref putty-mcp
```

You can rerun a completed build from any branch that already has a workflow run:

```sh
gh run rerun <run-id>
gh run watch <run-id> --exit-status
gh run download <run-id> -n putty-mcp-linux-amd64
gh run download <run-id> -n putty-mcp-windows-amd64
gh run download <run-id> -n putty-mcp-macos-x86_64
gh run download <run-id> -n putty-mcp-macos-arm64
```

The Linux artifact contains a tarball and its SHA-256 checksum. The Windows artifact contains `putty-api.exe`, `putty-api-safe.exe`, `putty-mcp.exe`, and `SHA256SUMS`. Each macOS artifact contains a tarball for one architecture and its SHA-256 checksum. All packages include this README and the licence.
