"""
Issues #58 and #22: a CPU fault or a stack overflow halts the system with a
message that says where, repeats it, and leaves USB alive.  Runs last, as each
test crashes the board and resets it with picotool.
"""

import re
import time

from harness import CheckFailed, Context, check
from pico import Pico, PicoError

TRIES = 4


def crash(p: Pico, mode: str, title: str) -> str:
    """Run a mode that crashes; return the message, once it came twice.  The
    board may restart USB first, so the port can drop and come back."""
    message = rf"!!! {title} !!![\s\S]*?System halted"
    try:
        p.start(f"run hwtest {mode}")
        for _ in range(TRIES):
            try:
                first = p.expect(message, timeout=10.0, since=0)
                return p.expect(message, timeout=10.0, since=first.end()).group(0)
            except PicoError as e:
                if "connection lost" not in str(e):
                    raise
                p.close()
                time.sleep(0.5)
                p.connect(shell=False)
        raise CheckFailed(f"the port kept dropping after {mode}")
    finally:
        p.reboot(force=True)


def check_fault(p: Pico, core: int) -> None:
    """A bad read on `core` is reported with its place."""
    text = crash(p, f"fault{core}", "CPU FAULT")
    check(f"Core   : {core}, in a thread" in text, f"message names core {core}:\n{text}")
    check('"hwt-crash"' in text, f"message names the thread:\n{text}")
    check(re.search(r"PC     : 0x10[0-9A-F]{6}", text) is not None,
          f"message has a PC in flash:\n{text}")


def test_fault_on_core0(ctx: Context) -> None:
    check_fault(ctx.pico, 0)


def test_fault_on_core1(ctx: Context) -> None:
    check_fault(ctx.pico, 1)


def test_stack_overflow(ctx: Context) -> None:
    text = crash(ctx.pico, "overflow", "STACK OVERFLOW")
    check('"hwt-crash"' in text, f"message names the thread:\n{text}")
    check("0x12345678" in text, f"message shows the canary:\n{text}")
