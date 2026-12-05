"""Smoke tests: the board runs the flashed kit and the shell answers."""

import os
import re

from harness import Context, check, requires


def test_info_matches_kit(ctx: Context) -> None:
    out = ctx.pico.cmd("info")
    m = re.search(r"picoOS v(\d+\.\d+\.\d+)", out)
    running = m.group(1) if m else ""
    check(running != "", "info prints the picoOS version")
    if ctx.version:
        check(running == ctx.version,
              f"running v{running}, flashed kit is v{ctx.version}")
    if "wifi" in ctx.features:
        check("WiFi      : CYW43" in out, "info reports WiFi")
        check("Bluetooth : CYW43" in out, "info reports Bluetooth")
    if "display" in ctx.features:
        check("Display   :" in out, "info reports the display")


def test_help_lists_commands(ctx: Context) -> None:
    out = ctx.pico.cmd("help")
    names = {ln.split()[0] for ln in ctx.pico.lines(out) if ln.startswith("  ")}
    want = {"info", "help", "ps", "threads", "kill", "killproc", "mem", "ls",
            "cat", "rm", "fs", "reboot", "update", "trace", "run"}
    if "wifi" in ctx.features:
        want |= {"wifi", "bt"}
    if "display" in ctx.features:
        want |= {"display", "led"}
    check(want <= names, f"help is missing {sorted(want - names)}")


def test_kernel_processes_running(ctx: Context) -> None:
    procs = ctx.pico.processes()
    check(1 in procs and procs[1]["alive"], "kernel process (PID 1) is alive")
    check(2 in procs and procs[2]["alive"], "shell process (PID 2) is alive")
    names = {t["name"] for t in ctx.pico.threads().values()}
    check({"idle", "idle1", "shell"} <= names, f"core threads present, got {sorted(names)}")


def test_hwtest_app_present(ctx: Context) -> None:
    out = ctx.pico.cmd("run")
    check(re.search(r"^\s+hwtest$", out, re.M) is not None,
          "this kit has the hwtest app (built with demo apps)")


@requires("wifi")
def test_wifi_status(ctx: Context) -> None:
    out = ctx.pico.cmd("wifi status")
    check("WiFi state:" in out, "wifi status answers")


@requires("wifi")
def test_connect_refuses_long_name(ctx: Context) -> None:
    """#47: a name over 32 characters used to overwrite the driver's memory."""
    p = ctx.pico
    for n in (33, 100):
        check("too long" in p.cmd("wifi connect " + "n" * n), f"{n} characters are refused")
    check("WiFi state: down" in p.cmd("wifi status"), "nothing was started")
    out = p.cmd("wifi scan", timeout=20.0)
    check("SSID" in out or "No networks" in out, f"the radio still works: {out!r}")


@requires("network")
def test_scan_keeps_connection(ctx: Context) -> None:
    """#49: a one-shot scan must not report a working connection as down.
    Set HWTEST_SSID and HWTEST_PASSWORD to run it; the device log shows them."""
    p = ctx.pico
    out = p.cmd(f"wifi connect {os.environ['HWTEST_SSID']} "
                f"{os.environ.get('HWTEST_PASSWORD', '')}", timeout=45.0)
    check("Connected" in out, "joins the network")
    try:
        p.cmd("wifi scan", timeout=20.0)
        out = p.cmd("wifi status")
        check("WiFi state: up" in out, f"still up after a scan: {out!r}")
    finally:
        p.cmd("wifi disconnect")


@requires("ap")
def test_access_point(ctx: Context) -> None:
    """The board's own network starts, restarts on new settings, and stops."""
    p = ctx.pico
    try:
        check("Failed" in p.cmd("wifi ap hwtest short"), "a short password is refused")
        for channel in (6, 11):
            out = p.cmd(f"wifi ap picoOS-hwtest hwtest-pass {channel}", timeout=10.0)
            check("Access point on: 192.168.77.1" in out, f"starts on channel {channel}")
        check("netcon" in p.cmd("threads"), "the console thread runs")
        out = p.cmd("wifi ap leases")
        check(out.count(" free") == 8 and "192.168.77.10 " in out and "192.168.77.17 " in out,
              f"wifi ap leases lists 8 free addresses: {out!r}")
    finally:
        p.cmd("wifi ap off", timeout=10.0)
    check("Access point off" in p.cmd("wifi ap"), "stops")
    check("Access point off" in p.cmd("wifi ap leases"), "no leases when off")
