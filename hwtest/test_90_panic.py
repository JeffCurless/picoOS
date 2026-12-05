"""
Issues #58 and #22: a CPU fault or a stack overflow halts the system with a
message that says where, repeats it, and leaves USB alive.  So does a lock
wait past the timeout in a PICOOS_LOCK_DEBUG build.  Runs last, as each test
crashes the board and resets it with picotool.
"""

import re
import time

from harness import CheckFailed, Context, check, requires
from pico import Pico, PicoError

TRIES = 4


def crash(p: Pico, mode: str, title: str, wait: float = 10.0,
          intro: str | None = None) -> str:
    """Run a mode that crashes; return the message, once it came twice.  The
    board may restart USB first, so the port can drop and come back.  wait:
    seconds from the start to the first message.  intro: a regex the mode
    prints before it crashes; its text is put in front of the message."""
    message = rf"!!! {title} !!![\s\S]*?System halted"
    try:
        p.start(f"run hwtest {mode}")
        pre = p.expect(intro, timeout=10.0, since=0).group(0) + "\n" if intro else ""
        for _ in range(TRIES):
            try:
                first = p.expect(message, timeout=wait, since=0)
                return pre + p.expect(message, timeout=10.0, since=first.end()).group(0)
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


@requires("lockdebug")
def test_deadlock_report(ctx: Context) -> None:
    """A thread blocked on a mutex past PICOOS_LOCK_TIMEOUT_MS halts the system
    with a report naming it, the holder, and where each locked."""
    p = ctx.pico
    m = re.search(r"Lock debug: on, (\d+) ms timeout", p.cmd("info"))
    check(m is not None, "info shows the lock timeout")
    timeout_s = int(m.group(1)) / 1000.0 if m else 5.0
    text = crash(p, "deadlock", "DEADLOCK DETECTED", wait=timeout_s + 10.0,
                 intro=r"holder tid \d+ locks at line \d+[\s\S]*?waiter tid \d+ locks at line \d+")
    hold = re.search(r"holder tid (\d+) locks at line (\d+)", text)
    wait = re.search(r"waiter tid (\d+) locks at line (\d+)", text)
    check(hold is not None and wait is not None, "hwtest printed both sides")
    if hold is None or wait is None:
        return
    check("Lock     : mutex" in text, f"report names a mutex:\n{text}")
    check(re.search(rf'Waiting  : TID {wait.group(1)} "hwt-dlwait"  at \S*hwtest\.c:'
                    rf"{wait.group(2)}  ", text) is not None,
          f"report names the waiter and its line:\n{text}")
    check(re.search(rf"Holder   : TID {hold.group(1)}  at \S*hwtest\.c:{hold.group(2)}\b",
                    text) is not None,
          f"report names the holder and its line:\n{text}")
