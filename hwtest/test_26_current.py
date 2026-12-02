"""
Issue #42: CURRENT_TCB must be the calling thread even if the thread is moved to
the other core while it reads it.  See mode_current() in src/apps/hwtest.c.
"""

from harness import check


def test_device_current(ctx):
    p = ctx.pico
    since = p.mark()
    p.cmd("run hwtest current")
    m = p.expect(r"\[hwtest\] current: RESULT: (PASS|FAIL)", timeout=30.0, since=since)
    fails = [ln for ln in p.text_since(since).split("\n") if "FAIL " in ln]
    check(m.group(1) == "PASS", f"device test current failed: {fails}")
