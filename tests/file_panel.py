#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Linux terminal smoke tests. Run python3 tests/file_panel.py ./bin/btop."""

import fcntl
import os
from pathlib import Path
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
from contextlib import contextmanager


def resize(fd, height, width=140):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", height, width, 0, 0))


def read_until(fd, marker, timeout=5):
    output = bytearray()
    deadline = time.monotonic() + timeout
    while marker not in output:
        if not select.select([fd], [], [], max(0, deadline - time.monotonic()))[0]:
            raise AssertionError((marker, output[-500:]))
        try:
            output.extend(os.read(fd, 65536))
        except OSError:
            raise AssertionError(output[-500:]) from None
    return output


@contextmanager
def panel(root, path, width=0):
    (root / "btop/btop.conf").write_text(
        f'file_panel_width = {width}\n'
        f'file_panel_path = "{path}"\nfile_panel_title = "TestPanel"\n'
        'file_panel_rows = 3\nupdate_ms = 200\nshown_boxes = "cpu mem net proc"\n'
    )
    master, slave = pty.openpty()
    resize(master, 40)
    env = dict(os.environ, XDG_CONFIG_HOME=str(root), TERM="xterm-256color", LC_ALL="C.UTF-8")
    with subprocess.Popen([sys.argv[1]], stdin=slave, stdout=slave, stderr=slave, env=env) as proc:
        os.close(slave)
        try:
            yield master, proc
            os.write(master, b"q")
            assert proc.wait(timeout=3) == 0
        finally:
            if proc.poll() is None:
                proc.kill()
            os.close(master)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "btop").mkdir()
    source = root / "text with spaces"
    with panel(root, source) as (fd, proc):
        read_until(fd, b"[Cannot open file]")
        source.write_bytes(b"\x1b]777;BAD\x07\x00\xff" + "Grüße 界".encode()
                           + b"\n" + b"x" * 512 + b"\nthird row\nfourth row\n")
        output = read_until(fd, b"third row")
        assert "Grüße 界".encode() in output
        assert b"\x1b]777;" not in output and b"x" * 140 not in output
        assert b"fourth row" not in output and b"TestPanel" in output
        replacement = root / "replacement"
        replacement.write_text("replacement text")
        replacement.replace(source)
        read_until(fd, b"replacement text")
        resize(fd, 24)
        proc.send_signal(signal.SIGWINCH)
        read_until(fd, b"replacement text")
        resize(fd, 12)
        proc.send_signal(signal.SIGWINCH)
        read_until(fd, b"replacement text")
        resize(fd, 11)
        proc.send_signal(signal.SIGWINCH)
        read_until(fd, b"cpu")
        assert b"TestPanel" not in read_until(fd, b"cpu")
        resize(fd, 40)
        proc.send_signal(signal.SIGWINCH)
        read_until(fd, b"replacement text")
    with panel(root, "/proc/version") as (fd, _):
        read_until(fd, b"Linux version")
    source.write_text("a" * 32 + "wrapped-path")
    with panel(root, source, width=36) as (fd, proc):
        output = read_until(fd, b"wrapped-path")
        assert b"\x1b[2;107f" + b"a" * 32 in output
        assert b"\x1b[3;107fwrapped-path" in output
        resize(fd, 7, 116)
        proc.send_signal(signal.SIGWINCH)
        read_until(fd, b"cpu")
        assert b"TestPanel" not in read_until(fd, b"cpu")
        resize(fd, 7, 180)
        proc.send_signal(signal.SIGWINCH)
        assert b"\x1b[3;147fwrapped-path" in read_until(fd, b"wrapped-path")
    source.unlink()
    os.mkfifo(source)
    with panel(root, source) as (fd, _):
        read_until(fd, b"TestPanel")
        with subprocess.Popen(["sh", "-c", 'echo fifo-data > "$1"', "sh", source]) as writer:
            try:
                read_until(fd, b"fifo-data")
            finally:
                if writer.poll() is None:
                    writer.kill()
    with panel(root, "/dev/zero") as (fd, _):
        read_until(fd, b"TestPanel")
        read_until(fd, b"TestPanel")
print("File panel smoke tests passed")
