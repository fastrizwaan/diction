#!/usr/bin/env python3
"""Make built-in paths of a library relative to the AppImage's folder, which is
the current folder of Diction and of the programs it starts: "/usr/x" becomes
".////x", which has the same length. PATH=NEW puts NEW there instead, filled up
with zero bytes.

usage: relative-paths.py LIBRARY PATH[=NEW]...

Every PATH has to be in the library, so that a change in a new runtime is
noticed when the AppImage is built.
"""
import sys

library, paths = sys.argv[1], sys.argv[2:]
with open(library, "rb") as file:
    data = file.read()
for path in paths:
    path, _, new = path.partition("=")
    old, new = path.encode(), new.encode()
    if new:
        old += b"\0"
        assert len(new) < len(old)
        new = new.ljust(len(old), b"\0")
    else:
        assert old.startswith(b"/usr/")
        new = b".////" + old[5:]
    # As a whole string only: after a zero byte
    count = data.count(b"\0" + old)
    if not count:
        sys.exit(f"{library}: {path} not found")
    data = data.replace(b"\0" + old, b"\0" + new)
    print(f"{library}: {path}: {count}")
with open(library, "r+b") as file:
    file.write(data)
