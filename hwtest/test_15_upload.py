"""
console.py --upload (#50): a file arrives unchanged or not at all, the exit
status says which, and its text never runs as shell commands.
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile

from harness import Context, check
from pico import Pico

CONSOLE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools", "console.py")
F = "hwt_up.txt"


def _upload(p: Pico, content: bytes, dest: str) -> tuple[int, str]:
    """Run console.py --upload on our port; returns (exit status, output)."""
    port = p.device
    with tempfile.NamedTemporaryFile() as f:
        f.write(content)
        f.flush()
        p.close()
        try:
            r = subprocess.run([sys.executable, CONSOLE, "--port", port, "--upload", f.name, dest],
                               capture_output=True, text=True, timeout=120,
                               check=False)
        finally:
            p.connect()
    return r.returncode, r.stdout + r.stderr


def test_upload_is_exact(ctx: Context) -> None:
    p = ctx.pico
    body = [f"row {i}: > pico> \\ ' \" # {'x' * (i % 90)}" for i in range(50)]
    body += ["", "  indented, and spaces at the end  ", "y" * 127, "..", " ."]
    room = 4096 - sum(len(ln) + 1 for ln in body)
    while room > 0:                      # fill the file to its very end
        n = min(room, 101)
        body.append("f" * (n - 1))
        room -= n
    try:
        rc, out = _upload(p, ("\n".join(body) + "\n").encode(), F)
        check(rc == 0 and "Done" in out, f"upload succeeds: {out[-300:]!r}")
        since = p.start(f"cat {F}")          # not cmd(): the text has prompts in it
        p.sync()
        check("\n" + "\n".join(body) + "\n" in p.text_since(since),
              "the file holds exactly the lines sent")
        rc, out = _upload(p, b"", F)
        check(rc == 0, f"an empty file can be uploaded: {out[-300:]!r}")
    finally:
        p.cmd(f"rm {F}")


def test_upload_refuses_what_cannot_be_stored(ctx: Context) -> None:
    p = ctx.pico
    for what, content, dest in (("a space in the name", b"rm x\n", "my file"),
                                ("a long name", b"rm x\n", "n" * 16),
                                ("a tab", b"a\tb\n", F),
                                ("non-ASCII text", "caf\u00e9\n".encode(), F),
                                ("a line of 128 characters", b"z" * 128, F),
                                ("a '.' line", b"a\n.\nb\n", F)):
        rc, out = _upload(p, content, dest)
        check(rc == 1 and "ERROR" in out, f"{what} is refused: {rc} {out[-200:]!r}")
    names = p.cmd("ls")
    check(F not in names and "my" not in names.split(), f"no file was made: {names!r}")


def _free_kb(p: Pico) -> int:
    """Free space from the footer of ls."""
    m = re.search(r"(\d+) KB free of (\d+) KB", p.cmd("ls"))
    check(m is not None, "ls ends with the free space")
    assert m is not None
    return int(m.group(1))


def test_upload_large_file(ctx: Context) -> None:
    """A file of several clusters (format 3, 0.8.0): uploads, reads back
    exactly, survives a reboot, and its space comes back on rm."""
    p = ctx.pico
    body = [f"{i:05d} " + "abcdefghijklmnopqrstuvwxyz0123456789"[i % 36] * (i % 97)
            for i in range(420)]                  # about 21 KB
    text = "\n".join(body) + "\n"
    free0 = _free_kb(p)
    try:
        rc, out = _upload(p, text.encode(), F)
        check(rc == 0 and "Done" in out, f"a {len(text)}-byte upload succeeds: {out[-300:]!r}")
        free1 = _free_kb(p)
        check(free0 - free1 >= len(text) // 1024,
              f"free space went down by the file: {free0} -> {free1} KB")
        for when in ("after the upload", "after a reboot"):
            since = p.start(f"cat {F}")
            p.sync(timeout=30.0)
            check("\n" + text in p.text_since(since).replace("\r\n", "\n"),
                  f"cat shows the whole file {when}")
            if when == "after the upload":
                p.reboot()
    finally:
        p.cmd(f"rm {F}")
    check(_free_kb(p) == free0, "rm gives the space back")


def test_refused_upload_runs_nothing(ctx: Context) -> None:
    """Another app holds the only write buffer, so `fs write` cannot open the
    file.  The text must not reach the shell: here it would make a file."""
    p = ctx.pico
    since = p.mark()
    p.cmd("run hwtest holdfile")
    pid = p.expect(r"holdfile: pid (\d+) ", since=since).group(1)
    try:
        rc, out = _upload(p, b"run hwtest leakfile\nrun hwtest leakfile\n", F)
        check(rc == 1 and "cannot open" in out, f"reported as refused: {rc} {out[-300:]!r}")
    finally:
        p.cmd(f"killproc {pid}")
    since = p.mark()
    p.sync()
    check("hwt_leak.txt" not in p.cmd("ls") and "leakfile" not in p.text_since(since),
          "the text did not run as commands")
    p.cmd("rm hwt_hold.txt")
