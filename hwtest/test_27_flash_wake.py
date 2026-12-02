"""
Issue #43: a thread that wakes during a flash erase must not run before core 1
has been released.  See mode_flash_wake() in src/apps/hwtest.c.
"""

from harness import check


def test_device_flash_wake(ctx):
    p = ctx.pico
    since = p.mark()
    p.cmd("run hwtest flash-wake")
    m = p.expect(r"\[hwtest\] flash-wake: RESULT: (PASS|FAIL)", timeout=60.0, since=since)
    fails = [ln for ln in p.text_since(since).split("\n") if "FAIL " in ln]
    p.cmd("rm hwt_wake.txt")
    check(m.group(1) == "PASS", f"device test flash-wake failed: {fails}")
