#!/usr/bin/env python3
"""Verify that extract does not acquire dynamic llama.cpp/ggml dependencies."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys


def run(command):
    return subprocess.run(command, check=True, text=True, capture_output=True).stdout


def windows_dumpbin():
    found = shutil.which("dumpbin")
    if found:
        return found
    installer = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"))
    vswhere = installer / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if vswhere.exists():
        result = subprocess.run(
            [
                str(vswhere),
                "-latest",
                "-products",
                "*",
                "-requires",
                "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                "-find",
                r"VC\Tools\MSVC\**\bin\Hostx64\x64\dumpbin.exe",
            ],
            check=True,
            text=True,
            capture_output=True,
        )
        candidates = result.stdout.splitlines()
        if candidates:
            return candidates[0]
    raise RuntimeError("dumpbin.exe was not found in the Visual Studio installation")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--fully-static", action="store_true")
    args = parser.parse_args()
    if not args.binary.is_file():
        parser.error(f"binary does not exist: {args.binary}")

    if sys.platform == "darwin":
        dependencies = run(["otool", "-L", str(args.binary)]).lower()
        forbidden = ("libllama", "libggml")
    elif sys.platform == "win32":
        dependencies = run([windows_dumpbin(), "/DEPENDENTS", str(args.binary)]).lower()
        forbidden = (
            "llama.dll",
            "ggml",
            "vcruntime",
            "msvcp",
            "ucrtbase",
            "api-ms-win-crt",
        )
    else:
        dynamic = run(["readelf", "-d", str(args.binary)])
        dependencies = dynamic.lower()
        forbidden = ("libllama", "libggml")
        if args.fully_static and "there is no dynamic section" not in dependencies:
            raise RuntimeError("expected a fully static ELF binary with no dynamic section")

    matches = [name for name in forbidden if name in dependencies]
    if matches:
        raise RuntimeError(f"unexpected dynamic dependencies: {', '.join(matches)}")
    print(f"static tokenizer linkage verified: {args.binary}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, subprocess.CalledProcessError, RuntimeError) as error:
        print(f"static linkage check failed: {error}", file=sys.stderr)
        sys.exit(1)
