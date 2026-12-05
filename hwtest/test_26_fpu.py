"""
Issue #57: the context switch must save the FPU registers (RP2350).  See
mode_fpu() in src/apps/hwtest.c.  The RP2040 has no FPU and always passes.
"""

from harness import Context, run_device_test


def test_device_fpu(ctx: Context) -> None:
    run_device_test(ctx.pico, "fpu", timeout=30.0)
