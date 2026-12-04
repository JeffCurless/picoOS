"""
Issue #43: a thread that wakes during a flash erase must not run before core 1
has been released.  See mode_flash_wake() in src/apps/hwtest.c.
"""

from harness import Context, run_device_test


def test_device_flash_wake(ctx: Context) -> None:
    try:
        run_device_test(ctx.pico, "flash-wake", timeout=60.0)
    finally:
        ctx.pico.cmd("rm hwt_wake.txt")
