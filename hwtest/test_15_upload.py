"""
console.py --upload (#50): a file arrives unchanged or not at all, the exit
status says which, and its text never runs as shell commands.
"""

from __future__ import annotations

import os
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
                                ("a file over 4096 bytes", b"w" * 99 + b"\n" + b"v\n" * 2000, F),
                                ("a '.' line", b"a\n.\nb\n", F)):
        rc, out = _upload(p, content, dest)
        check(rc == 1 and "ERROR" in out, f"{what} is refused: {rc} {out[-200:]!r}")
    names = p.cmd("ls")
    check(F not in names and "my" not in names.split(), f"no file was made: {names!r}")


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
