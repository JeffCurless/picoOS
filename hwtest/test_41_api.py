"""
The app-facing API, positive and negative: every syscall through
syscall_dispatch(), the timer, flash and device-ID checks of dev_ioctl(),
the message queue and mutex calls, and kmalloc() refusals (incl. a size
that wraps when rounded up).  See mode_api() in src/apps/hwtest.c.
"""

from harness import Context, run_device_test


def test_device_api(ctx: Context) -> None:
    run_device_test(ctx.pico, "api")
