"""
harness.py — what test modules import: check(), requires(), heap_used(),
run_device_test(), Context
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from typing import Callable

from pico import Pico


class CheckFailed(AssertionError):
    """A check() in a test did not hold."""


def check(cond: bool, what: str) -> None:
    """Fail the test with `what` unless cond holds.  (Not a bare assert:
    python -O would strip those.)"""
    if not cond:
        raise CheckFailed(what)


def requires(*features: str) -> Callable[[TestFn], TestFn]:
    """Mark a test as needing kit features, e.g. @requires("wifi", "display").
    Tests whose features the kit lacks are reported as SKIP."""
    def wrap(fn: TestFn) -> TestFn:
        setattr(fn, "requires", set(features))
        return fn
    return wrap


@dataclass
class Context:
    """What each test is given: the board, and what is known about its kit."""
    pico: Pico
    kit: str | None            # path of the flashed kit, None with --no-flash
    version: str | None        # "0.4.8", parsed from the kit name
    board: str                 # pico | picow | pico2 | pico2w
    variant: str               # ND | D | D2
    # wifi, ap, bt, display, led, slow, network, lockdebug
    features: set[str] = field(default_factory=set)
    notes: list[str] = field(default_factory=list)

    def info(self, text: str) -> None:
        """Report text under this test's result line (and in the log)."""
        self.notes.append(text)
        self.pico.note(text)


TestFn = Callable[[Context], None]


def heap_used(p: Pico) -> int:
    """Bytes of the kernel heap in use, from `mem`."""
    m = re.search(r"Used\s*:\s*(\d+) bytes", p.cmd("mem"))
    check(m is not None, "mem shows the heap in use")
    return int(m.group(1)) if m else 0


def run_device_test(p: Pico, mode: str, timeout: float = 20.0) -> None:
    """Run a self-checking `run hwtest <mode>` and fail unless it says PASS."""
    since = p.mark()
    p.cmd(f"run hwtest {mode}")
    m = p.expect(rf"\[hwtest\] {mode}: RESULT: (PASS|FAIL)", timeout=timeout, since=since)
    fails = [ln for ln in p.text_since(since).split("\n") if "FAIL " in ln]
    check(m.group(1) == "PASS", f"device test {mode} failed: {fails}")
