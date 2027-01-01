#!/usr/bin/env python3
"""CI-only workaround for the Samsung 4.19.325 kernel tree.

`include/linux/bpf.h` in this tree uses `struct bpf_map_memory memory;`
inside `struct bpf_map` but never defines the type (the tree backported the
bpf memory-accounting member without the struct).  Any translation unit that
includes <net/sock.h> (-> <linux/filter.h> -> <linux/bpf.h>) fails to build.

This inserts the two-field definition right before `struct bpf_map {` when it
is missing; it is a no-op on trees that already define it and only edits the
kernel tree copy on the CI runner (the module source is not affected).

Usage: fix_kernel_headers.py <kernel source dir>
"""
import os
import sys

DEF = """struct bpf_map_memory {
\tu32 pages;
\tstruct user_struct *user;
};

"""


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    ksrc = sys.argv[1]
    path = os.path.join(ksrc, "include", "linux", "bpf.h")
    if not os.path.isfile(path):
        print("bpf.h not found at %s" % path)
        return 1
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    if "struct bpf_map_memory {" in text:
        print("bpf_map_memory already defined - nothing to do")
        return 0
    if "struct bpf_map {" not in text:
        print("struct bpf_map not found in bpf.h")
        return 1
    text = text.replace("struct bpf_map {", DEF + "struct bpf_map {", 1)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    print("inserted struct bpf_map_memory into %s" % path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
