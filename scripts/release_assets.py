#!/usr/bin/env python3
"""Verify built release assets and publish the tagged GitHub release."""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import sys

from release_ref import create_tag, verify

ASSETS = (
    "extract-linux-musl-x86_64-gguf", "extract-linux-musl-x86_64-no-gguf",
    "extract-macos-universal-gguf", "extract-macos-universal-no-gguf",
    "extract-windows-x64-gguf.exe", "extract-windows-x64-no-gguf.exe",
)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def verify_assets(root):
    root = Path(root).resolve()
    dist = root / "dist"
    if not dist.is_dir():
        raise ValueError("dist/ must contain the downloaded native build artifacts")
    present = sorted(entry.name for entry in dist.iterdir())
    if present != sorted(ASSETS):
        raise ValueError("release artifact directory must contain exactly: " + ", ".join(ASSETS))
    assets = []
    for name in ASSETS:
        path = dist / name
        if not path.is_file() or path.is_symlink():
            raise ValueError("release asset must be a regular non-symlink file: " + name)
        assets.append(path)
    sums = dist / "SHA256SUMS"
    with sums.open("w", encoding="utf-8", newline="\n") as stream:
        for path in assets:
            stream.write(f"{sha256(path)}  {path.name}\n")
    return assets + [sums]


def publish(root, repository, tag, revision, *, create=False, do_publish=False):
    if create and not do_publish:
        raise ValueError("--create-tag requires --publish")
    root = Path(root).resolve()
    if not isinstance(revision, str) or not re.fullmatch(r"[0-9a-f]{40}", revision, re.ASCII):
        raise ValueError("asset verification requires the normalized release SHA")
    result = subprocess.run(["git", "rev-parse", "HEAD"], cwd=root, check=True,
                            capture_output=True, text=True, encoding="utf-8")
    if result.stdout.strip() != revision:
        raise ValueError("publication checkout must match the resolved release SHA")
    assets = verify_assets(root)
    if create:
        create_tag(root, repository, tag, revision)
        verify(root, tag, revision)
    sizes = ", ".join(f"{path.name} {path.stat().st_size} bytes"
                      for path in assets if path.name != "SHA256SUMS")
    notes = (f"Release {tag} built from commit {revision}.\n\n"
             "The `-gguf` binaries support GGUF tokenization and chunks; "
             "`-no-gguf` binaries omit both features.\n\n"
             f"Binary sizes: {sizes}.\n\n"
             "SHA256SUMS contains the SHA-256 digest of every attached binary.")
    subprocess.run(["gh", "release", "create", tag, *(str(path) for path in assets),
                    "--repo", repository, "--verify-tag", "--title", tag, "--notes", notes],
                   cwd=root, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", default=".")
    parser.add_argument("--repository", required=True)
    parser.add_argument("--tag", required=True)
    parser.add_argument("--sha", required=True)
    parser.add_argument("--publish", action="store_true",
                        help="publish verified assets; default only verifies without creating tags/releases")
    parser.add_argument("--create-tag", action="store_true",
                        help="create a new main-only version tag after asset verification; requires --publish")
    args = parser.parse_args()
    try:
        if args.create_tag and not args.publish:
            raise ValueError("--create-tag requires --publish")
        if args.publish:
            publish(args.root, args.repository, args.tag, args.sha,
                    create=args.create_tag, do_publish=args.publish)
        else:
            for asset in verify_assets(args.root):
                print(asset)
        print("Release assets verified.")
    except (ValueError, OSError, KeyError, TypeError, subprocess.SubprocessError) as error:
        parser.exit(2, f"release asset verification/publication failed: {error}\n")


if __name__ == "__main__":
    sys.exit(main())
