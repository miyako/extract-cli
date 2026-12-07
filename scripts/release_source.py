#!/usr/bin/env python3
"""Source-only version commits and immutable-source Build preflight.

The only version surfaces are the CMake project declaration and the
EXTRACT_VERSION header definition; both must always carry the same stable
X.Y.Z version. Release tags are v-prefixed (vX.Y.Z) per docs/specs/meta.md.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

from release_ref import TAG, available, require_main

CMAKE = "CMakeLists.txt"
CMAKE_PATTERN = (r"(?i)(?P<prefix>\bproject\(\s*extract\s+VERSION\s+)"
                 r"(?P<version>[^\s)]+)(?P<suffix>)")
HEADER = os.path.join("include", "extract", "extract.h")
HEADER_PATTERN = r'(?P<prefix>#define EXTRACT_VERSION ")(?P<version>[^"\r\n]+)(?P<suffix>")'
STABLE = r"(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)"
SURFACES = ((CMAKE, CMAKE_PATTERN), (HEADER, HEADER_PATTERN))


def git(root, *arguments):
    return subprocess.run(["git", *arguments], cwd=root, check=True,
                          capture_output=True, text=True, encoding="utf-8").stdout.strip()


def stable(version):
    if not isinstance(version, str) or not re.fullmatch(STABLE, version):
        raise ValueError("version must be stable X.Y.Z without leading zeros")
    return tuple(map(int, version.split(".")))


def dispatch_source(root, env=None):
    env = os.environ if env is None else env
    ref, revision = env.get("GITHUB_REF", ""), env.get("GITHUB_SHA", "")
    if env.get("GITHUB_EVENT_NAME") != "workflow_dispatch" or not ref.startswith("refs/heads/"):
        raise ValueError("release actions require an explicitly selected branch dispatch")
    git(root, "check-ref-format", ref)
    if not re.fullmatch(r"[0-9a-f]{40}", revision, flags=re.ASCII):
        raise ValueError("dispatch requires a full normalized source SHA")
    if git(root, "rev-parse", "HEAD") != revision:
        raise ValueError("checkout must match the immutable dispatch SHA")
    if git(root, "status", "--porcelain", "--untracked-files=all"):
        raise ValueError("release source checkout must be clean, including the index")
    return ref, revision


def fetch_branch(root, ref):
    remote = "refs/remotes/origin/" + ref.removeprefix("refs/heads/")
    git(root, "fetch", "--no-tags", "origin", "+" + ref + ":" + remote)
    return remote


def surfaces(root):
    """Read and validate every version surface before any mutation."""
    version = None
    found = []
    for relative, pattern in SURFACES:
        path = Path(root) / relative
        if not path.is_file() or any(p.is_symlink() for p in (path, *path.parents)):
            raise ValueError(f"version input must be a regular non-symlink file: {relative}")
        text = path.read_text(encoding="utf-8")
        matches = list(re.finditer(pattern, text, re.MULTILINE))
        if len(matches) != 1:
            raise ValueError(f"expected exactly one version surface in {relative}")
        current = matches[0]["version"]
        stable(current)
        if version is not None and current != version:
            raise ValueError(f"inconsistent version in {relative}: {current}")
        version = current
        found.append((relative, pattern, text))
    return version, found


def published_tags(root):
    tags = git(root, "tag", "--list").splitlines()
    return [stable(tag[1:]) for tag in tags if re.fullmatch(TAG, tag)]


def next_version(root, mode):
    """Increment the higher of the synchronized source and release history."""
    if mode not in ("patch", "minor", "major"):
        raise ValueError("mode must be patch, minor, or major")
    version, _ = surfaces(root)
    major, minor, patch = max([stable(version), *published_tags(root)])
    value = {"patch": (major, minor, patch + 1), "minor": (major, minor + 1, 0),
             "major": (major + 1, 0, 0)}[mode]
    return ".".join(map(str, value))


def apply(root, version, stage=False):
    """Rewrite every version surface to the new version, in memory first."""
    stable(version)
    _, found = surfaces(root)
    changed_paths = []
    for relative, pattern, before in found:
        after = re.sub(pattern, lambda m: m["prefix"] + version + m["suffix"],
                       before, flags=re.MULTILINE)
        if after == before:
            raise ValueError(f"version bump did not change {relative}")
        (Path(root) / relative).write_text(after, encoding="utf-8")
        changed_paths.append(relative)
    if stage:
        git(root, "add", "--", *changed_paths)
    return {"changed_paths": changed_paths}


def bump(root, repository, mode, env=None):
    ref, revision = dispatch_source(root, env)
    remote = fetch_branch(root, ref)
    if git(root, "rev-parse", remote) != revision:
        raise ValueError("selected branch moved since dispatch; run Bump version again")
    version = next_version(root, mode)
    changed = apply(root, version, stage=True)["changed_paths"]
    if not changed:
        raise ValueError("version bump did not change any source metadata")
    git(root, "-c", "user.name=github-actions[bot]", "-c",
        "user.email=41898282+github-actions[bot]@users.noreply.github.com",
        "commit", "-m", "Bump version to " + version)
    git(root, "push", "origin", "HEAD:" + ref)
    return {"version": version, "tag": "v" + version,
            "source_sha": git(root, "rev-parse", "HEAD"), "branch": ref}


def preflight(root, repository, env=None):
    require_main(env)
    ref, revision = dispatch_source(root, env)
    version, _ = surfaces(root)
    remote = fetch_branch(root, ref)
    git(root, "merge-base", "--is-ancestor", revision, remote)
    history = published_tags(root)
    if history and stable(version) <= max(history):
        raise ValueError("source version must exceed stable release history; run Bump version first")
    tag = "v" + version
    available(root, repository, tag)
    return {"source_sha": revision, "release_tag": tag}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", default=".")
    parser.add_argument("--repository", required=True)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("preflight")
    commands.add_parser("bump").add_argument("--mode", choices=("patch", "minor", "major"), required=True)
    args = parser.parse_args()
    try:
        result = (bump(args.root, args.repository, args.mode) if args.command == "bump"
                  else preflight(args.root, args.repository))
        if os.environ.get("GITHUB_OUTPUT"):
            with Path(os.environ["GITHUB_OUTPUT"]).open("a", encoding="utf-8") as stream:
                for key, value in result.items():
                    stream.write(f"{key}={value}\n")
        print(json.dumps(result))
    except (ValueError, OSError, KeyError, TypeError, subprocess.SubprocessError) as error:
        parser.exit(2, f"release source validation failed: {error}\n")


if __name__ == "__main__":
    main()
