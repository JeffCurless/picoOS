"""
Issue #41: a thread that wakes must preempt a lower-priority one at once, not
when that thread's 10 ms slice ends.  The device times it: see mode_wake().
"""

from harness import check


def test_device_wake(ctx):
    p = ctx.pico
    since = p.mark()
    p.cmd("run hwtest wake")
    m = p.expect(r"\[hwtest\] wake: RESULT: (PASS|FAIL)", timeout=60.0, since=since)
    fails = [ln for ln in p.text_since(since).split("\n") if "FAIL " in ln]
    check(m.group(1) == "PASS", f"device test wake failed: {fails}")
