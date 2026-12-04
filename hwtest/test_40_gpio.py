"""
Issues #16 and #32: what /dev/gpio allows and refuses.  See mode_gpio() in
src/apps/hwtest.c.  It drives GPIO 22, which must have nothing connected.
"""

from harness import Context, run_device_test


def test_device_gpio(ctx: Context) -> None:
    run_device_test(ctx.pico, "gpio")
