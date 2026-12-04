"""
Starting apps: the argument of `run` is freed (#34), errors say what is wrong,
and AUTORUN= works.
"""

import re

from harness import Context, check
from pico import Pico

CONFIG = "config.txt"


def _heap_used(p: Pico) -> int:
    m = re.search(r"Used\s*:\s*(\d+) bytes", p.cmd("mem"))
    check(m is not None, "mem shows the heap in use")
    return int(m.group(1)) if m else 0


def test_run_argument_is_freed(ctx: Context) -> None:
    """The demo apps ignore their argument, and used to keep it for ever."""
    p = ctx.pico
    before = _heap_used(p)
    for app in ("producer", "consumer", "sensor"):
        for _ in range(3):
            out = p.cmd(f"run {app} {'x' * 60}")
            m = re.search(r"PID (\d+)", out)
            check(m is not None, f"run {app}: {out!r}")
            if m:
                p.cmd(f"killproc {m.group(1)}")
    p.wait_until(lambda: _heap_used(p) == before, timeout=3.0,
                 what=f"the heap in use to be back at {before} bytes")


def test_unknown_app(ctx: Context) -> None:
    p = ctx.pico
    before = _heap_used(p)
    out = p.cmd("run nosuchapp argument")
    check("run: app 'nosuchapp' not found" in out, f"an unknown app is reported: {out!r}")
    check(_heap_used(p) == before, "and its argument is freed")


def test_autorun(ctx: Context) -> None:
    """AUTORUN= starts the app at boot, with a PID of its own range."""
    p = ctx.pico
    old = p.cmd(f"cat {CONFIG}")
    saved = None if "cannot open" in old else p.lines(old)
    try:
        p.cmd(f"fs write {CONFIG} AUTORUN=sensor")
        p.reboot()
        pids = [pid for pid, proc in p.processes().items() if proc["name"] == "sensor"]
        check(len(pids) == 1 and 50 <= pids[0] <= 99, f"sensor runs with a PID in 50-99: {pids}")
    finally:
        p.cmd(f"rm {CONFIG}")
        if saved is not None:
            since = p.start(f"fs write {CONFIG}")
            p.expect(r"\n> ", since=since)
            p.type_lines([*saved, "."])
        p.reboot()
