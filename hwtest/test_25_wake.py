"""
Issue #41: a thread that wakes must preempt a lower-priority one at once, not
when that thread's 10 ms slice ends.  The device times it: see mode_wake().
"""

from harness import Context, run_device_test


def test_device_wake(ctx: Context) -> None:
    run_device_test(ctx.pico, "wake", timeout=60.0)
