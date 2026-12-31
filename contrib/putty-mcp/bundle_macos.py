"""Bundle the Conda GTK runtime used by the macOS PuTTY clients."""

import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess


SYSTEM_PREFIXES = ("/usr/lib/", "/System/Library/")
RUNTIME_PATH = "@executable_path/lib"


def output(*args):
    return subprocess.check_output(args, text=True)


def load_commands(binary):
    for block in output("otool", "-l", binary).split("\nLoad command "):
        command = re.search(r"^\s*cmd (LC_\w+)$", block, re.MULTILINE)
        value = re.search(r"^\s*(?:name|path) (.+) \(offset \d+\)$", block, re.MULTILINE)
        if command and value:
            yield command[1], value[1]


def bundle_dependencies(clients, prefix, destination):
    source_dir = prefix / "lib"
    destination.mkdir()
    queue = list(clients)
    bundled = set()
    while queue:
        for command, path in load_commands(queue.pop()):
            if not command.endswith("_DYLIB") or command == "LC_ID_DYLIB":
                continue
            if path.startswith(SYSTEM_PREFIXES):
                continue
            if not path.startswith("@rpath/") or Path(path).name != path.removeprefix("@rpath/"):
                raise ValueError(f"Unexpected dependency {path}")
            name = Path(path).name
            if name in bundled:
                continue
            source = source_dir / name
            if not source.resolve(strict=True).is_relative_to(source_dir):
                raise ValueError(f"Dependency resolves outside the GTK environment: {source}")
            shutil.copy2(source, destination / name)
            bundled.add(name)
            queue.append(source)
    return {f"lib/{name}" for name in bundled}


def bundle_notices(prefix, destination, dependencies):
    destination.mkdir()
    covered = set()
    packages = []
    for metadata in sorted((prefix / "conda-meta").glob("*.json")):
        record = json.loads(metadata.read_text())
        files = dependencies.intersection(record.get("files", ()))
        if not files:
            continue
        covered.update(files)
        archive = Path(record["extracted_package_dir"])
        notices = archive / "info" / "licenses"
        package = destination / record["name"]
        if notices.is_dir():
            shutil.copytree(notices, package)
        else:
            package.mkdir()
        recipe = archive / "info" / "recipe"
        for name in ("meta.yaml", "recipe.yaml"):
            if (recipe / name).is_file():
                shutil.copy2(recipe / name, package / name)
        packages.append({key: record[key] for key in ("name", "version", "build", "license", "url")
                         if key in record})
    if covered != dependencies:
        raise ValueError(f"Missing Conda package metadata for {sorted(dependencies - covered)}")
    (destination / "packages.json").write_text(json.dumps(packages, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path, help="Conda prefix containing GTK 3")
    parser.add_argument("package", type=Path, help="Staging directory containing both PuTTY clients")
    args = parser.parse_args()
    prefix = args.prefix.resolve()
    clients = [args.package / name for name in ("putty-api", "putty-api-safe")]
    dependencies = bundle_dependencies(clients, prefix, args.package / "lib")
    bundle_notices(prefix, args.package / "third-party", dependencies)

    for binary in clients:
        rpaths = [path for kind, path in load_commands(binary) if kind == "LC_RPATH"]
        changes = [arg for path in rpaths if path != RUNTIME_PATH for arg in ("-delete_rpath", path)]
        if RUNTIME_PATH not in rpaths:
            changes.extend(("-add_rpath", RUNTIME_PATH))
        if changes:
            subprocess.run(["install_name_tool", *changes, binary], check=True)
        subprocess.run(["codesign", "--force", "--sign", "-", binary], check=True)


if __name__ == "__main__":
    main()
