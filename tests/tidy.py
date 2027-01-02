#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Delete the big files a passed test left (tests/tidy.sh).

    python3 tests/tidy.py build/NAME...

In each folder: disk images and saved machine states (by their extension)
and Wine prefixes (a folder with drive_c and system.reg). A folder that is
not there is fine. Refused, with nothing deleted: every name that is not
plainly build/NAME, and a build or NAME that is a link. Links inside are
not followed (a link to an image goes, what it points to stays), and a
folder on another file system is not entered.
"""
import os
import re
import shutil
import stat
import sys
import time

IMAGES = (".img", ".raw", ".vdi", ".vhd", ".vhdx", ".avhdx", ".vmdk", ".qcow2", ".vmgs", ".state", ".snap")
NAME = re.compile(r"build/[A-Za-z0-9_][A-Za-z0-9_.-]*")


def fail(text):
    sys.exit("tidy: " + text)


def check(arg):
    """The folder ARG names, or None if there is none."""
    if not NAME.fullmatch(arg):
        fail("refused: %r is not build/NAME" % arg)
    for path in ("build", arg):
        try:
            st = os.lstat(path)
        except FileNotFoundError:
            return None
        if not stat.S_ISDIR(st.st_mode):
            fail("refused: %s is a link or no folder" % path)
    return arg


def tidy(fd, dev):
    """Delete in the open folder FD; names are resolved in it, never by path."""
    for name in os.listdir(fd):
        if name in ("", ".", "..") or "/" in name:
            fail("refused: a file named %r" % name)
        st = os.stat(name, dir_fd=fd, follow_symlinks=False)
        if not stat.S_ISDIR(st.st_mode):
            if name.lower().endswith(IMAGES) and (stat.S_ISREG(st.st_mode) or stat.S_ISLNK(st.st_mode)):
                os.unlink(name, dir_fd=fd)
            continue
        if st.st_dev != dev:
            continue
        sub = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=fd)
        try:
            inside = os.listdir(sub)
            prefix = "drive_c" in inside and "system.reg" in inside
            if not prefix:
                tidy(sub, dev)
        finally:
            os.close(sub)
        if prefix:
            for wait in (1, 1, 2, 3, 5, 0):        # Wine writes its registry for a moment after the last program
                try:
                    shutil.rmtree(name, dir_fd=fd)     # follows no links
                    break
                except OSError:
                    if name not in os.listdir(fd):
                        break
                    if not wait:
                        raise
                    time.sleep(wait)


def main(args):
    if not shutil.rmtree.avoids_symlink_attacks:
        fail("refused: this Python cannot delete a tree without following links")
    for folder in [f for f in [check(a) for a in args] if f]:     # every name is checked first
        fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            tidy(fd, os.fstat(fd).st_dev)
        finally:
            os.close(fd)


if __name__ == "__main__":
    main(sys.argv[1:])
