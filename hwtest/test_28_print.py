"""
Issue #44: output must not be lost when a thread is preempted while it prints.
Three threads print numbered lines at once; see mode_print() in
src/apps/hwtest.c.  Every line must arrive, whole and in order.
"""

import re

from harness import Context, check

LINE = re.compile(r"\[prt\] ([LHO])(\d{3}) abcdefghijklmnopqrstuvwxyz0123456789 end\r?$", re.M)


def test_concurrent_output_is_complete(ctx: Context) -> None:
    p = ctx.pico
    since = p.mark()
    p.start("run hwtest print")
    m = p.expect(r"print: (\d) of 3 threads done, (\d+) lines each", timeout=90.0, since=since)
    check(m.group(1) == "3", f"only {m.group(1)} of 3 threads finished")
    count = int(m.group(2))
    got: dict[str, list[int]] = {"L": [], "H": [], "O": []}
    for who, n in LINE.findall(p.text_since(since)):
        got[who].append(int(n))
    bad = [f"{who}: {len(nums)} of {count} lines" for who, nums in got.items()
           if nums != list(range(count))]
    check(not bad, "output lost or damaged: " + ", ".join(bad))
