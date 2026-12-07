"""Resolve and audit non-system Mach-O dependencies before signing a macOS app."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess


MACH_O_MAGICS = {
    bytes.fromhex(value) for value in (
        "feedface", "cefaedfe", "feedfacf", "cffaedfe",
        "cafebabe", "bebafeca", "cafebabf", "bfbafeca",
    )
}
SYSTEM_PREFIXES = ("/System/Library/", "/usr/lib/")
LOAD_COMMANDS = {
    "LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB",
    "LC_LOAD_UPWARD_DYLIB", "LC_LAZY_LOAD_DYLIB",
}
LOAD_VALUE = re.compile(r"\s+(name|path) (.+) \(offset \d+\)$")


def is_mach_o(path: Path) -> bool:
    if path.is_symlink() or not path.is_file():
        return False
    with path.open("rb") as file:
        return file.read(4) in MACH_O_MAGICS


def load_commands(path: Path) -> dict:
    result = {"libraries": {}, "rpaths": [], "id": None, "minimums": []}
    command = None
    for line in subprocess.check_output(["otool", "-l", path], text=True).splitlines():
        field = line.strip().split(maxsplit=1)
        if len(field) != 2:
            continue
        if field[0] == "cmd":
            command = field[1]
        elif command == "LC_BUILD_VERSION" and field[0] == "minos":
            result["minimums"].append(field[1])
        elif command == "LC_VERSION_MIN_MACOSX" and field[0] == "version":
            result["minimums"].append(field[1])
        elif (entry := LOAD_VALUE.fullmatch(line)) is not None:
            _, value = entry.groups()
            if command in LOAD_COMMANDS:
                result["libraries"][value] = command
            elif command == "LC_RPATH" and value not in result["rpaths"]:
                result["rpaths"].append(value)
            elif command == "LC_ID_DYLIB":
                result["id"] = value
    return result


class Bundle:
    def __init__(self, bundle: Path, library_dirs: list):
        self.root = bundle.resolve()
        self.frameworks = self.root / "Contents/Frameworks"
        self.executable = self.root / "Contents/MacOS/lanremote"
        self.frameworks.mkdir(parents=True, exist_ok=True)
        self.library_dirs = library_dirs
        self.copied_sources = {}
        self.original = {}
        main = load_commands(self.executable)
        self.main_rpaths = main["rpaths"]
        self.bundle_rpath = "@executable_path/../Frameworks"
        if self.bundle_rpath not in self.main_rpaths:
            subprocess.run(["install_name_tool", "-add_rpath", self.bundle_rpath, self.executable], check=True)
            self.main_rpaths.append(self.bundle_rpath)

    def contains(self, file: Path) -> bool:
        resolved = file.resolve()
        return resolved == self.root or self.root in resolved.parents

    def expand(self, name: str, owner: Path) -> Path:
        if name == "@loader_path" or name.startswith("@loader_path/"):
            return owner.parent / name[len("@loader_path"):].lstrip("/")
        if name == "@executable_path" or name.startswith("@executable_path/"):
            return self.executable.parent / name[len("@executable_path"):].lstrip("/")
        return Path(name)

    def resolve(self, name: str, owner: Path, rpaths: list, audit: bool = False):
        source_owner = self.original.get(owner, owner)
        candidates = []
        if name.startswith("@rpath/"):
            suffix = name[len("@rpath/"):]
            candidates.extend(self.expand(path, owner) / suffix for path in rpaths)
            candidates.extend(self.expand(path, self.executable) / suffix for path in self.main_rpaths)
            if not audit:
                candidates.extend(self.expand(path, source_owner) / suffix for path in rpaths)
                candidates.extend(path / suffix for path in self.library_dirs)
        elif name.startswith(("@loader_path/", "@executable_path/")) or Path(name).is_absolute():
            candidates.append(self.expand(name, owner))
            if not audit:
                candidates.append(self.expand(name, source_owner))
        if not audit:
            basename = Path(name).name
            candidates.append(self.frameworks / basename)
            candidates.extend(path / basename for path in self.library_dirs)
        for target in candidates:
            if audit and not self.contains(target):
                continue
            if target.is_file():
                return target.resolve()
        return None

    def include_library(self, name: str, source: Path) -> Path:
        if self.contains(source):
            return source
        framework = next((parent for parent in source.parents if parent.suffix == ".framework"), None)
        if framework is not None:
            destination = self.frameworks / framework.name
            relative = source.relative_to(framework)
            if not destination.exists():
                shutil.copytree(framework, destination, symlinks=True)
                for file in destination.rglob("*"):
                    if is_mach_o(file):
                        self.original[file.resolve()] = (framework / file.relative_to(destination)).resolve()
            result = destination / relative
            if not result.is_file():
                raise RuntimeError(f"Bundled framework has no matching binary for {source}")
            return result.resolve()
        destination = self.frameworks / Path(name).name
        previous = self.copied_sources.get(destination)
        if previous and previous != source:
            raise RuntimeError(f"Conflicting libraries for {destination.name}: {previous}, {source}")
        if not destination.exists():
            shutil.copy2(source, destination)
            self.copied_sources[destination] = source
            self.original[destination] = source
        return destination.resolve()

    def fix(self, owner: Path):
        info = load_commands(owner)
        edits = []
        for name in info["libraries"]:
            if name.startswith(SYSTEM_PREFIXES):
                continue
            # macdeployqt already produces portable references for many frameworks.
            existing = self.resolve(name, owner, info["rpaths"], audit=True)
            if existing is not None and not Path(name).is_absolute():
                continue
            source = self.resolve(name, owner, info["rpaths"])
            if source is None:
                raise RuntimeError(f"{owner.relative_to(self.root)} cannot resolve {name}")
            bundled = self.include_library(name, source)
            new_name = "@loader_path/" + os.path.relpath(bundled, owner.parent)
            edits.extend(("-change", name, new_name))

        if info["id"] and Path(info["id"]).is_absolute():
            location = os.path.relpath(owner, self.frameworks)
            if location.startswith(".."):
                location = owner.name
            edits.extend(("-id", "@rpath/" + location))
        for rpath in info["rpaths"]:
            resolved = self.expand(rpath, owner)
            if not rpath.startswith(("@loader_path", "@executable_path")) or not self.contains(resolved):
                edits.extend(("-delete_rpath", rpath))
        if edits:
            subprocess.run(["install_name_tool", *edits, owner], check=True)

    def binaries(self):
        return {file.resolve() for file in self.root.rglob("*") if is_mach_o(file)}

    def run(self):
        done = set()
        while pending := self.binaries() - done:
            for file in sorted(pending):
                self.fix(file)
                done.add(file)
        self.main_rpaths = load_commands(self.executable)["rpaths"]
        minimums = []
        for file in sorted(done):
            info = load_commands(file)
            minimums.extend(info["minimums"])
            for name in info["libraries"]:
                if name.startswith(SYSTEM_PREFIXES):
                    continue
                if Path(name).is_absolute() or self.resolve(name, file, info["rpaths"], audit=True) is None:
                    raise RuntimeError(f"Nonportable dependency {name} in {file.relative_to(self.root)}")
        for path in self.root.rglob("*"):
            if path.is_symlink() and (os.path.isabs(os.readlink(path)) or not self.contains(path)):
                raise RuntimeError(f"Nonportable symlink {path.relative_to(self.root)}")
        highest = max(minimums, key=lambda value: tuple(map(int, value.split(".")))) if minimums else "unknown"
        print(f"Audited {len(done)} Mach-O files; highest LC_BUILD_VERSION minimum: {highest}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path)
    parser.add_argument("library_directory", type=Path, nargs="*")
    args = parser.parse_args()
    Bundle(args.bundle, args.library_directory).run()
