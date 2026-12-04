#!/usr/bin/env python3
"""
Host tests for the Python tools: what can be checked without a board.
Run by ./build tests, or directly:  python3 tests/tools/test_tools.py
"""

from __future__ import annotations

import io
import os
import pty
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

TOOLS = Path(__file__).resolve().parents[2] / "tools"
sys.path.insert(0, str(TOOLS))
# tools/ is not a package, so it must be on the path before these imports.
# pylint: disable=wrong-import-position
import console  # noqa: E402
import mem_report  # noqa: E402
# pylint: enable=wrong-import-position

# The parts of a map file that mem_report.py reads.
MAP = """\
Memory Configuration

Name             Origin             Length             Attributes
FLASH            0x10000000         0x00200000         xr
RAM              0x20000000         0x00040000         xrw
SCRATCH_X        0x20040000         0x00001000         xrw
SCRATCH_Y        0x20041000         0x00001000         xrw

Linker script and memory map

.text           0x10000100     0x8000
.data           0x20000000      0x400 load address 0x10009000
.bss            0x20000400     0x3000
 .bss.fs_buffer
                0x20000400     0x1000 fs.c.o
 .bss.superblock_store
                0x20001400      0x900 fs.c.o
 .bss.tcb_pool  0x20001d00      0x800 task.c.o
                0x1000a000                        PROVIDE (__flash_binary_end = .)
"""


def _port(device: str, vid: int | None, pid: int | None, description: str) -> SimpleNamespace:
    return SimpleNamespace(device=device, vid=vid, pid=pid, description=description)


class FindPort(unittest.TestCase):
    """console.find_pico_port()"""

    def _find(self, *ports: SimpleNamespace) -> str | None:
        with mock.patch("serial.tools.list_ports.comports", return_value=list(ports)):
            return console.find_pico_port()

    def test_debug_probe_is_not_a_pico(self) -> None:
        probe = _port("/dev/probe", 0x2E8A, 0x0004, "Picoprobe CMSIS-DAP")
        pico = _port("/dev/pico", 0x2E8A, 0x000A, "Pico")
        self.assertEqual(self._find(probe, pico), "/dev/pico")
        self.assertIsNone(self._find(probe))

    def test_description_is_used_without_usb_ids(self) -> None:
        self.assertEqual(self._find(_port("/dev/x", None, None, "Raspberry Pi Pico")), "/dev/x")
        self.assertIsNone(self._find(_port("/dev/x", None, None, "n/a")))


class Terminal(unittest.TestCase):
    """console.py with an input that is not a terminal, or stops being one"""

    def test_needs_a_terminal(self) -> None:
        r = subprocess.run([sys.executable, str(TOOLS / "console.py"), "--port", "/dev/none"],
                           stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           timeout=20, check=False)
        self.assertEqual(r.returncode, 1)
        self.assertIn("needs a terminal", r.stderr)
        self.assertNotIn("Traceback", r.stderr)

    def test_waiting_ends_when_the_terminal_is_gone(self) -> None:
        for kind, (fd, other_end) in (("end of file", os.pipe()),
                                      ("error", pty.openpty()[::-1])):
            os.close(other_end)
            with self.subTest(read_gives=kind), \
                 mock.patch.object(console, "find_pico_port", return_value=None):
                # Used to loop for ever on end of file, and crash on an error.
                # pylint: disable-next=protected-access
                self.assertIsNone(console._wait_for_connection(None, 115200, fd))
            os.close(fd)


class MemReport(unittest.TestCase):
    """mem_report.py"""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()     # pylint: disable=consider-using-with
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)

    def _run(self, *args: str) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(sys, "argv", ["mem_report.py", *args]), \
             mock.patch.object(mem_report, "BUILDS", self.dir), \
             redirect_stdout(out), redirect_stderr(err):
            status = mem_report.main()
        return status, out.getvalue(), err.getvalue()

    def test_sizes(self) -> None:
        path = self.dir / "pico2stuff.elf.map"      # the name does not matter
        path.write_text(MAP, encoding="utf-8")
        mm = mem_report.parse_map(path)
        self.assertEqual(mem_report.chip_from_sram(mm.sram_total), "RP2040")
        self.assertEqual((mm.data, mm.bss, mm.flash_used), (0x400, 0x3000, 0xA000))
        self.assertEqual(mm.symbols, {"FS RAM buffers": 0x1900, "TCB pool": 0x800})
        self.assertEqual(mm.flash_sections, {"text": 0x8000, "data": 0x400})

    def test_refuses_what_is_not_a_map(self) -> None:
        path = self.dir / "x.map"
        path.write_text("not a map\n", encoding="utf-8")
        status, out, err = self._run(str(path))
        self.assertEqual((status, out), (1, ""))
        self.assertIn("is not the linker map", err)

    def test_default_is_the_newest_map(self) -> None:
        self.assertEqual(self._run()[0], 1)         # nothing built yet
        for age, board in ((10, "pico_D"), (20, "pico_ND")):
            path = self.dir / board / "src" / f"{board}.elf.map"
            path.parent.mkdir(parents=True)
            path.write_text(MAP, encoding="utf-8")
            os.utime(path, (1e9 - age, 1e9 - age))
        status, out, _ = self._run()
        self.assertEqual(status, 0)
        self.assertIn("pico_D.elf.map", out)


if __name__ == "__main__":
    unittest.main()
