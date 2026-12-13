#!/usr/bin/env python3
"""Make <dst> an exact copy of <src>: copy new / changed files, delete files and folders <src> does not have.

The build copies shaders/ next to the exe with this (CMakeLists.txt copy_shaders). A plain copy left files a later
commit deleted or renamed in bin/shaders, and the Team Render build id hashes that folder, so two PCs on the same
commit could disagree. Usage: python mirror_dir.py <src> <dst>
"""
import filecmp
import os
import shutil
import sys


def main(src, dst):
    src, dst = os.path.abspath(src), os.path.abspath(dst)
    if not os.path.isdir(src):
        print(f"mirror_dir: no source folder {src}", file=sys.stderr)
        return 1   # an empty walk would delete everything in dst
    os.makedirs(dst, exist_ok=True)
    copied = removed = 0
    for dp, dirs, files in os.walk(src):
        rel = os.path.relpath(dp, src)
        out = os.path.normpath(os.path.join(dst, rel))
        if os.path.isfile(out):
            os.remove(out)   # a file where the source now has a folder
        os.makedirs(out, exist_ok=True)
        for f in files:
            a, b = os.path.join(dp, f), os.path.join(out, f)
            if os.path.isdir(b):
                shutil.rmtree(b)   # a folder where the source now has a file
            if not os.path.isfile(b) or not filecmp.cmp(a, b, shallow=False):
                shutil.copy2(a, b)
                copied += 1
    for dp, dirs, files in os.walk(dst, topdown=False):
        rel = os.path.relpath(dp, dst)
        mirror = os.path.normpath(os.path.join(src, rel))
        for f in files:
            if not os.path.isfile(os.path.join(mirror, f)):
                os.remove(os.path.join(dp, f))
                removed += 1
        if rel != "." and not os.path.isdir(mirror):
            shutil.rmtree(dp, ignore_errors=True)
    if copied or removed:
        print(f"mirror_dir: {os.path.basename(dst)}: {copied} copied, {removed} removed")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1], sys.argv[2]))
