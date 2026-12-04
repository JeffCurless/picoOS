"""
Issue #10: `run producer` again must not strand a waiting consumer.
"""

import re

from harness import Context, check
from pico import Pico


def _start(p: Pico, app: str) -> int:
    out = p.cmd(f"run {app}")
    m = re.search(r"PID (\d+)", out)
    check(m is not None, f"run {app}: {out!r}")
    return int(m.group(1)) if m else 0


def test_consumer_survives_a_new_producer(ctx: Context) -> None:
    p = ctx.pico
    pids = []
    try:
        pids.append(_start(p, "consumer"))      # first: it must wait for a producer
        for _ in range(3):
            producer = _start(p, "producer")
            since = p.mark()
            p.expect(r"\[consumer\] core 1: received \d+", timeout=3.0, since=since)
            p.cmd(f"killproc {producer}")
        # Two producers at once feed the same consumer.
        pids += [_start(p, "producer"), _start(p, "producer")]
        since = p.mark()
        p.expect(r"(?s)(received \d+.*){4}", timeout=4.0, since=since)
    finally:
        for pid in pids:
            p.cmd(f"killproc {pid}")
