#!/usr/bin/env python3
"""Score extract's Markdown against docling's ground truth.

usage: python3 test/docling_compare.py path/to/extract DOCLING_TESTS_DATA FORMAT [FORMAT...]
  DOCLING_TESTS_DATA is docling's tests/data directory (a git clone of
  https://github.com/docling-project/docling). For each source in
  <fmt>/sources with a <fmt>/groundtruth/<name>.md, prints a text
  similarity (0-100, word level, order aware) and heading/table counts.
"""
import difflib
import os
import re
import subprocess
import sys


def words(md):
    md = re.sub(r"<!--.*?-->", " ", md, flags=re.S)          # image placeholders
    md = re.sub(r"^\|?[\s:|-]+\|[\s:|-]*$", " ", md, flags=re.M)  # table rules
    md = md.replace("\\_", "_").replace("&amp;", "&").replace("&lt;", "<").replace("&gt;", ">")
    md = re.sub(r"[#|*`>]", " ", md)
    return md.split()


def stats(md):
    return (len(re.findall(r"^#+ ", md, flags=re.M)),
            len(re.findall(r"^\|[-|]+\|$", md, flags=re.M)),
            len(re.findall(r"^\s*(?:[-*]|\d+\.) ", md, flags=re.M)))


def main():
    exe, root, fmts = sys.argv[1], sys.argv[2], sys.argv[3:]
    total, n = 0.0, 0
    for fmt in fmts:
        src_dir = os.path.join(root, fmt, "sources")
        gt_dir = os.path.join(root, fmt, "groundtruth", "docling_v2")
        if not os.path.isdir(gt_dir):
            gt_dir = os.path.join(root, fmt, "groundtruth")
        for name in sorted(os.listdir(src_dir)):
            gt = os.path.join(gt_dir, name + ".md")
            if not os.path.exists(gt):  # PDF ground truth drops the extension
                gt = os.path.join(gt_dir, os.path.splitext(name)[0] + ".md")
            if not os.path.exists(gt):
                continue
            p = subprocess.run([exe, "--to", "md", "--output-file", "-", os.path.join(src_dir, name)],
                               capture_output=True)
            ours = p.stdout.decode("utf-8", "replace")
            theirs = open(gt, encoding="utf-8").read()
            sm = difflib.SequenceMatcher(None, words(theirs), words(ours), autojunk=False)
            score = 100.0 * sm.ratio()
            total += score
            n += 1
            err = p.stderr.decode("utf-8", "replace").strip().splitlines()
            print(f"{score:5.1f}  {fmt:5} {name:45} rc={p.returncode} "
                  f"h/t/l docling={stats(theirs)} extract={stats(ours)}"
                  + (f"  [{err[-1][:80]}]" if p.returncode else ""))
    if n:
        print(f"mean {total / n:.1f} over {n} documents")


if __name__ == "__main__":
    main()
