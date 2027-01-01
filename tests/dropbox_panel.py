#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run python3 tests/dropbox_panel.py ./bin/btop on Linux."""

import fcntl
import os
from pathlib import Path
import pty
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import termios
import time


def expect(fd, marker):
    deadline = time.monotonic() + 7
    output = bytearray()
    while marker not in output:
        if not select.select([fd], [], [], max(0, deadline - time.monotonic()))[0]:
            raise AssertionError((marker, output[-400:]))
        output.extend(os.read(fd, 65536))
    return output


launcher = Path(__file__).resolve().parents[1] / "contrib/btop-dropbox"
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    shutil.copy2(sys.argv[1], root / "btop")
    config = root / "config/btop/btop.conf"
    config.parent.mkdir(parents=True)
    original = 'show_dropbox = true\nfile_panel_width = 37\nupdate_ms = 200\nfile_panel_title = "OldPanel"\nfile_panel_path = "/proc/version"\n'
    config.write_text(original)
    activity = root / "dropbox-activity"
    activity.write_text("""#!/bin/sh
test "$1" = --once || exit 1
if ! test -e "$TMPDIR/started"; then
    touch "$TMPDIR/started"
    echo "Dropbox unavailable" >&2
    exit 1
fi
printf 'Syncing 2 files\\n\\nfolder/my file.txt\\nsecond.txt\\n'
""")
    activity.chmod(0o755)
    env = dict(os.environ, PATH=tmp + ":" + os.environ["PATH"], TMPDIR=tmp,
               XDG_CONFIG_HOME=str(root / "config"), TERM="xterm-256color", LC_ALL="C.UTF-8")
    master, slave = pty.openpty()
    fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 140, 0, 0))
    with subprocess.Popen([launcher, "--rows", "2"], env=env,
                          stdin=slave, stdout=slave, stderr=slave) as proc:
        os.close(slave)
        try:
            output = expect(master, b"Dropbox unavailable")
            assert b"OldPanel" not in output
            assert b"folder/my file.txt" in expect(master, b"(+1 more)")
            os.write(master, b"q")
            assert proc.wait(timeout=2) == 0
        finally:
            if proc.poll() is None:
                proc.terminate()
            os.close(master)
    assert config.read_text() == original
    assert not list(root.glob("btop-dropbox-*"))
    activity.write_text("""#!/bin/sh
echo 'Syncing 5 files'
echo
echo 'folder/my file.txt'
echo 'kod/os_setup/credentials/openwrt-backups/flint2-d4anmoj4.tar.gz'
echo 'abcdefghijklmnopqrstuvwxyz0123456789.pdf'
echo 'long-parent-directory-name-here/研究資料/file.txt'
echo 'last.txt'
""")
    # Normal btop must honor the persistent setting and leave the file source intact.
    for enabled in (True, False):
        config.write_text(original if enabled else original.replace("show_dropbox = true", "show_dropbox = false"))
        master, slave = pty.openpty()
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 140, 0, 0))
        with subprocess.Popen([root / "btop"], env=env, stdin=slave, stdout=slave, stderr=slave) as proc:
            os.close(slave)
            try:
                if enabled:
                    output = expect(master, b"last.txt")
                    assert b"Dropbox" in output and b"folder/my file.txt" in output
                    assert "…/flint2-d4anmoj4.tar.gz".encode() in output
                    assert "abcdefghijklmnop…yz0123456789.pdf".encode() in output
                    assert "…/研究資料/file.txt".encode() in output
                    assert b"long-parent-directory" not in output
                else:
                    assert b"OldPanel" in expect(master, b"Linux version")
                os.write(master, b"q")
                assert proc.wait(timeout=2) == 0
            finally:
                if proc.poll() is None:
                    proc.kill()
                os.close(master)
        assert f"show_dropbox = {str(enabled).lower()}" in config.read_text()
print("Dropbox panel smoke test passed")
