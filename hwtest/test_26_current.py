"""
Issue #42: CURRENT_TCB must be the calling thread even if the thread is moved to
the other core while it reads it.  See mode_current() in src/apps/hwtest.c.
"""

from harness import Context, run_device_test


def test_device_current(ctx: Context) -> None:
    run_device_test(ctx.pico, "current", timeout=30.0)
