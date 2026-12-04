"""
Starting apps: the argument of `run` is freed (#34), errors say what is wrong,
two runs of pi do not disturb each other (#19), and config.txt is read (#23).
"""

import re
from collections.abc import Iterator
from contextlib import contextmanager

from harness import Context, check, requires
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


def test_two_pi_runs(ctx: Context) -> None:
    """Each run has its own workers and results, and frees them."""
    p = ctx.pico
    before = _heap_used(p)
    since = p.mark()
    p.cmd("run pi")
    p.cmd("run pi single")
    p.expect(r"(?s)(elapsed.*){2}", timeout=60.0, since=since)
    text = p.text_since(since)
    check(text.count("4/4 workers done") == 2, "both runs waited for their own workers")
    totals = re.findall(r"total hits : (\d+)", text)
    check(len(totals) == 2 and totals[0] == totals[1], f"and got the same result: {totals}")
    p.wait_until(lambda: _heap_used(p) == before, timeout=3.0,
                 what=f"the heap in use to be back at {before} bytes")


def _write_config(p: Pico, lines: list[str]) -> None:
    since = p.start(f"fs write {CONFIG}")
    p.expect(r"\n> ", since=since)
    p.type_lines([*lines, "."])


@contextmanager
def _config(p: Pico, lines: list[str]) -> Iterator[str]:
    """Reboot with these lines in config.txt, and give what the shell printed
    at boot.  Then put the old file back and reboot again."""
    old = p.cmd(f"cat {CONFIG}")
    saved = None if "cannot open" in old else p.lines(old)
    try:
        _write_config(p, lines)
        p.reboot()
        yield p.text_since(0)       # reboot() starts an empty buffer
    finally:
        p.cmd(f"rm {CONFIG}")
        if saved is not None:
            _write_config(p, saved)
        p.reboot()


def _check_autorun(p: Pico) -> None:
    pids = [pid for pid, proc in p.processes().items() if proc["name"] == "sensor"]
    check(len(pids) == 1 and 50 <= pids[0] <= 99, f"sensor runs with a PID in 50-99: {pids}")


def test_autorun(ctx: Context) -> None:
    """AUTORUN= starts the app at boot, with a PID of its own range."""
    with _config(ctx.pico, ["AUTORUN=sensor"]):
        _check_autorun(ctx.pico)


def test_config_is_read_to_its_end(ctx: Context) -> None:
    """Spaces do not matter, nor does the length of the file or of a line."""
    lines = ["# " + "x" * 98 for _ in range(6)]
    lines += ["AUTORUN=", "XAUTORUN=producer", "  AUTORUN =  sensor  ", "AUTORUN=consumer"]
    with _config(ctx.pico, lines):
        _check_autorun(ctx.pico)
        names = {proc["name"] for proc in ctx.pico.processes().values()}
        check(not names & {"producer", "consumer"}, f"and nothing else was started: {names}")


@requires("display")
def test_button_apps(ctx: Context) -> None:
    """A button is only bound to an app that exists."""
    p = ctx.pico
    with _config(p, ["BUTTONA=nosuchapp"]) as boot:
        check("BUTTONA: app 'nosuchapp' not found" in boot, f"the shell says so at boot: {boot!r}")
        check(not any(t["name"] == "btn-mon" for t in p.threads().values()), "nothing is bound")
    with _config(p, ["BUTTONA=nosuchapp", "BUTTONB = sensor "]) as boot:
        check("btn B -> sensor" in boot, f"B is bound: {boot!r}")
        check(any(t["name"] == "btn-mon" for t in p.threads().values()), "btn-mon runs")
