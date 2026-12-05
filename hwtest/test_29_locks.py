"""
Issue #13: spinlocks do not run out, can be held inside each other, and each
event-flags waiter wakes for its own flags.
"""

from harness import Context, run_device_test


def test_device_locks(ctx: Context) -> None:
    run_device_test(ctx.pico, "locks", timeout=60.0)
