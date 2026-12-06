#!/usr/bin/env python3
"""Check extract's JSON against docling-core, and its md/text against the
markdown/text docling-core renders from that same JSON.

usage: python3 test/conformance.py path/to/extract [corpus_dir]
Requires: pip install docling-core
"""
import json
import os
import subprocess
import sys

from docling_core.types.doc import DoclingDocument


def run(exe, fmt, path):
    out = subprocess.run([exe, "--to", fmt, "--output-file", "-", path],
                         capture_output=True, check=True)
    return out.stdout.decode("utf-8")


def main():
    exe = sys.argv[1]
    corpus = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(__file__), "corpus")
    failures = 0
    for name in sorted(os.listdir(corpus)):
        path = os.path.join(corpus, name)
        try:
            doc = DoclingDocument.model_validate(json.loads(run(exe, "json", path)))
        except Exception as e:  # noqa: BLE001
            print(f"FAIL {name}: json does not validate: {e}")
            failures += 1
            continue
        for fmt, expected in (("md", doc.export_to_markdown()), ("text", doc.export_to_text())):
            got = run(exe, fmt, path).rstrip("\n")
            if got != expected.rstrip("\n"):
                failures += 1
                print(f"FAIL {name} --to {fmt}")
                import difflib
                for line in difflib.unified_diff(expected.splitlines(), got.splitlines(),
                                                 "docling-core", "extract", lineterm=""):
                    print("   ", line)
            else:
                print(f"ok   {name} --to {fmt}")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
