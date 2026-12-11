#!/usr/bin/env python3
"""
run.py — picoOS hardware test runner
====================================
Flashes a kit onto an attached board with `picotool load <kit> --force`,
then runs the hardware tests (hwtest/test_*.py) through the USB shell.

Usage
-----
  python3 hwtest/run.py                     # flash newest picowos_D kit, run all
  python3 hwtest/run.py --no-flash          # test whatever the board runs now
  python3 hwtest/run.py -k kill             # only tests whose name contains "kill"
  python3 hwtest/run.py --kit kits/picowos_D-v0.4.8.uf2
  python3 hwtest/run.py --board pico2w --variant D2
  python3 hwtest/run.py --board pico2pw --variant D2   # Pimoroni Pico Plus 2 W
  python3 hwtest/run.py --list              # list tests and exit
  python3 hwtest/run.py -v                  # show device output live
  python3 hwtest/run.py --slow              # include slow tests (scantest, ~75 s)
  HWTEST_SSID=name HWTEST_PASSWORD=pw python3 hwtest/run.py   # also join a network

Build the kits first (./build, or ./build wifi).  Close any console.py on
the port: the runner opens it exclusively.  The full device log goes to
hwtest/logs/<time>.log.  Exit status: 0 if every test passed (or was
skipped), 1 otherwise.
"""

from __future__ import annotations

import argparse
import glob
import importlib
import inspect
import io
import os
import re
import sys
import time
import traceback
from dataclasses import dataclass
from typing import Iterator, NamedTuple

from harness import CheckFailed, Context, TestFn
from pico import Pico, PicoError

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

KIT_PREFIX = {"ND": "{b}os-v", "D": "{b}os_D-v", "D2": "{b}os_D2-v"}


class KitName(NamedTuple):
    """What the file name of a kit says."""
    board: str
    variant: str
    version: str


class Test(NamedTuple):
    """One test function; name is module.function."""
    name: str
    fn: TestFn

    @property
    def requires(self) -> set[str]:
        """The features it needs, from @requires(...)."""
        features: set[str] = getattr(self.fn, "requires", set())
        return features


@dataclass
class Result:
    """How one test ended: PASS, FAIL, ERROR or SKIP."""
    status: str
    seconds: float = 0.0
    message: str = ""


def kit_features(board: str, variant: str) -> set[str]:
    """The features a kit should have, for @requires(...)."""
    f = set()
    if board.endswith("w"):
        f |= {"wifi", "bt"}
        if (board, variant) != ("picow", "D2"):   # PICOOS_WIFI_AP default
            f.add("ap")
    if variant in ("D", "D2"):
        f |= {"display", "led"}
    return f


def parse_kit_name(path: str) -> KitName | None:
    """kits/picowos_D-v0.4.8.uf2 -> ("picow", "D", "0.4.8")."""
    m = re.match(r"(pico2?p?w?)os(?:_(D2?))?-v(\d+\.\d+\.\d+)(?:_INJ)?\.uf2$",
                 os.path.basename(path))
    if not m:
        return None
    return KitName(m.group(1), m.group(2) or "ND", m.group(3))


def newest_kit(board: str, variant: str) -> str | None:
    """The kit in kits/ with the highest version, or None."""
    prefix = KIT_PREFIX[variant].format(b=board)
    found = []
    for p in glob.glob(os.path.join(ROOT, "kits", prefix + "*.uf2")):
        parsed = parse_kit_name(p)
        if parsed and parsed.board == board and parsed.variant == variant:
            found.append((tuple(int(x) for x in parsed.version.split(".")), p))
    return max(found)[1] if found else None


def discover(pattern: str | None) -> Iterator[Test]:
    """The tests whose name contains pattern, in file order, then source order."""
    for path in sorted(glob.glob(os.path.join(HERE, "test_*.py"))):
        mod = importlib.import_module(os.path.splitext(os.path.basename(path))[0])
        fns = [(n, f) for n, f in inspect.getmembers(mod, inspect.isfunction)
               if n.startswith("test_") and f.__module__ == mod.__name__]
        fns.sort(key=lambda nf: inspect.getsourcelines(nf[1])[1])
        for name, fn in fns:
            full = f"{mod.__name__}.{name}"
            if pattern is None or pattern in full:
                yield Test(full, fn)


def build_arg_parser() -> argparse.ArgumentParser:
    """The command line; see the top of this file."""
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--board", default="picow",
                    choices=["pico", "picow", "pico2", "pico2w", "pico2pw"])
    ap.add_argument("--variant", default="D", choices=["ND", "D", "D2"])
    ap.add_argument("--kit", help="UF2 to flash (default: newest matching kit in kits/)")
    ap.add_argument("--no-flash", action="store_true", help="skip picotool load")
    ap.add_argument("--port", "-p", help="serial port (auto-detected)")
    ap.add_argument("-k", dest="pattern", help="run tests whose name contains this")
    ap.add_argument("--list", action="store_true", help="list tests and exit")
    ap.add_argument("-v", "--verbose", action="store_true", help="echo device output")
    ap.add_argument("-x", "--exitfirst", action="store_true", help="stop at first failure")
    ap.add_argument("--slow", action="store_true",
                    help="also run tests marked @requires(\"slow\") (minutes each)")
    return ap


def list_tests(tests: list[Test]) -> None:
    """Print each test and the features it needs."""
    for test in tests:
        print(f"{test.name:<60} requires: {','.join(sorted(test.requires)) or '-'}")


def make_context(args: argparse.Namespace) -> Context | None:
    """Choose the kit and open the log.  None if there is no kit to flash."""
    board, variant, version, kit = args.board, args.variant, None, None
    if not args.no_flash:
        kit = args.kit or newest_kit(board, variant)
        if kit is None:
            print(f"no {KIT_PREFIX[variant].format(b=board)}*.uf2 in kits/ — run ./build first")
            return None
        parsed = parse_kit_name(kit)
        if parsed:
            board, variant, version = parsed

    os.makedirs(os.path.join(HERE, "logs"), exist_ok=True)
    log_path = os.path.join(HERE, "logs", time.strftime("%Y%m%d-%H%M%S") + ".log")
    ctx = Context(pico=Pico(port=args.port, log_path=log_path, echo=args.verbose),
                  kit=kit, version=version, board=board,
                  variant=variant, features=kit_features(board, variant))
    if args.slow:
        ctx.features.add("slow")
    if "wifi" in ctx.features and os.environ.get("HWTEST_SSID"):
        ctx.features.add("network")
    return ctx


def set_up_board(ctx: Context) -> bool:
    """Flash the kit, if there is one, and connect."""
    try:
        if ctx.kit:
            print(f"flashing {os.path.relpath(ctx.kit, ROOT)} ...")
            ctx.pico.flash(ctx.kit)
        print("connecting ...")
        ctx.pico.connect(timeout=40.0)
    except PicoError as e:
        print(f"SETUP FAILED: {e}")
        return False
    # Not in the kit's name: a PICOOS_LOCK_DEBUG build says so in `info`.
    if "Lock debug: on" in ctx.pico.cmd("info"):
        ctx.features.add("lockdebug")
    log =os.path.relpath(ctx.pico.log.name, ROOT) if ctx.pico.log else "-"
    print(f"board {ctx.board}, variant {ctx.variant}, features "
          f"{','.join(sorted(ctx.features)) or '-'}; log {log}\n")
    return True


def run_test(ctx: Context, test: Test) -> Result:
    """Run one test and print how it went."""
    missing = test.requires - ctx.features
    if missing:
        needs = "needs " + ",".join(sorted(missing))
        print(f"SKIP  {test.name}  ({needs})")
        return Result("SKIP", message=needs)

    ctx.pico.note(f"TEST {test.name}")
    t0 = time.monotonic()
    result = Result("PASS")
    try:
        ctx.pico.sync()           # every test starts at an idle prompt
        test.fn(ctx)
    except CheckFailed as e:
        result = Result("FAIL", message=str(e))
    except PicoError as e:
        result = Result("FAIL", message=f"board: {e}")
    # A mistake in one test must not stop the others, whatever it raises.
    except Exception:  # pylint: disable=broad-exception-caught
        result = Result("ERROR", message=traceback.format_exc(limit=3))
    result.seconds = time.monotonic() - t0

    print(f"{result.status:<5} {test.name}  ({result.seconds:.1f} s)")
    for text in ctx.notes + [result.message]:
        for ln in text.rstrip().splitlines():
            print(f"        {ln}")
    ctx.notes.clear()
    ctx.pico.note(f"{result.status} {test.name} {result.message}")
    return result


def recover(pico: Pico) -> bool:
    """Get the shell back after a failed test; reconnect if it is gone."""
    try:
        pico.sync(timeout=3.0)
    except PicoError:
        try:
            pico.close()
            pico.connect(timeout=30.0)
        except PicoError as e:
            print(f"board lost ({e}); stopping")
            return False
    return True


def run_tests(ctx: Context, tests: list[Test], exitfirst: bool) -> list[Result]:
    """Run the tests in order.  The list is short if the run had to stop."""
    results = []
    for test in tests:
        result = run_test(ctx, test)
        results.append(result)
        if result.status in ("FAIL", "ERROR") and (not recover(ctx.pico) or exitfirst):
            break
    return results


def main() -> int:
    """Returns the exit status: 0 if every test passed or was skipped."""
    if isinstance(sys.stdout, io.TextIOWrapper):
        sys.stdout.reconfigure(line_buffering=True)
    args = build_arg_parser().parse_args()

    tests = list(discover(args.pattern))
    if args.list:
        list_tests(tests)
        return 0
    if not tests:
        print("no tests match")
        return 1
    ctx = make_context(args)
    if ctx is None:
        return 1
    if not set_up_board(ctx):
        ctx.pico.shutdown()
        return 1
    results = run_tests(ctx, tests, args.exitfirst)
    ctx.pico.shutdown()

    n = {s: sum(1 for r in results if r.status == s) for s in ("PASS", "FAIL", "ERROR", "SKIP")}
    print(f"\n{n['PASS']} passed, {n['FAIL']} failed, {n['ERROR']} errors, "
          f"{n['SKIP']} skipped, {len(tests) - len(results)} not run")
    ok = n["FAIL"] == 0 and n["ERROR"] == 0 and len(results) == len(tests)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
