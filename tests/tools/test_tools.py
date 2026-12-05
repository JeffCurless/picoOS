#!/usr/bin/env python3
"""
Host tests for the Python tools: what can be checked without a board.
Run by ./build tests, or directly:  python3 tests/tools/test_tools.py
"""

from __future__ import annotations

import importlib.util
import io
import os
import pty
import socket
import subprocess
import sys
import tempfile
import termios
import threading
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

TOOLS = Path(__file__).resolve().parents[2] / "tools"
sys.path.insert(0, str(TOOLS))
# tools/ is not a package, so it must be on the path before these imports.
# pylint: disable=wrong-import-position
import serial  # noqa: E402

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
                0x20003400                        __end__ = .
                0x20040000                        __StackLimit = (ORIGIN (RAM) + LENGTH (RAM))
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


class TcpKeepaliveTest(unittest.TestCase):
    """#53: console.py --host must notice a board that was reset or switched off."""

    def test_keepalive_is_on(self) -> None:
        with socket.create_server(("127.0.0.1", 0)) as server, \
             mock.patch.object(console, "NETCON_PORT", server.getsockname()[1]):
            port = console.TcpSerial(console.TCP_PREFIX + "127.0.0.1")
            try:
                # pylint: disable-next=protected-access
                sock = port._sock
                self.assertEqual(sock.getsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE), 1)
                if hasattr(socket, "TCP_KEEPIDLE"):
                    self.assertEqual(sock.getsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPIDLE),
                                     console.KEEPALIVE_IDLE_S)
                    self.assertEqual(sock.getsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPCNT),
                                     console.KEEPALIVE_COUNT)
            finally:
                port.close()


class FakePort(console.TcpSerial):
    """A port that gives the chunks one read at a time, then is lost."""

    def __init__(self, *chunks: bytes):  # pylint: disable=super-init-not-called
        self.port = "fake"
        self.chunks = list(chunks)
        self.sent = b""

    @property
    def in_waiting(self) -> int:
        return 0

    def read(self, size: int = 1) -> bytes:
        if not self.chunks:
            raise serial.SerialException("gone")
        return self.chunks.pop(0)

    def write(self, data: bytes) -> None:
        self.sent += data


class LostPort(FakePort):
    """A port whose board goes away while it sends."""

    def flush(self) -> None:
        raise termios.error(5, "Input/output error")


class Session(unittest.TestCase):
    """console.py while it is connected, or tries to be"""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()     # pylint: disable=consider-using-with
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.tee = console.Tee(str(self.dir / "log"))
        self.addCleanup(self.tee.close)

    def _log(self) -> bytes:
        return (self.dir / "log").read_bytes()

    def _type(self, port: console.Connection, keys: bytes) -> bool:
        r, w = os.pipe()
        os.write(w, keys)
        try:
            # pylint: disable-next=protected-access
            return console._forward_keys(r, port, threading.Event(), False)
        finally:
            os.close(r)
            os.close(w)

    def test_board_lost_while_sending(self) -> None:
        self.assertFalse(self._type(LostPort(), b"x"))      # False: reconnect

    def test_keys_are_sent(self) -> None:
        port = FakePort()
        self.assertTrue(self._type(port, b"ps\n\x03"))
        self.assertEqual(port.sent, b"ps\r")

    def test_split_character_and_log(self) -> None:
        out = io.StringIO()
        with redirect_stdout(out):
            console.reader_thread(FakePort(b"a \xe2\x80", b"\x94 b"), self.tee, threading.Event())
        self.assertEqual(out.getvalue(), "a \u2014 b")
        self.assertEqual(self._log(), "a \u2014 b".encode())

    def test_upload_is_logged(self) -> None:
        (self.dir / "f").write_text("hi\n", encoding="utf-8")
        answers = [f"Unknown command: 'upload{os.getpid()}-0'\r\npico> ".encode(),
                   b"fs write f\r\n> ", b"hi\r\n> ",
                   b".\r\nfs write: wrote 3 bytes to 'f'\r\npico> "]
        with redirect_stdout(io.StringIO()):
            self.assertTrue(console.upload_file(FakePort(*answers), str(self.dir / "f"),
                                                "f", self.tee))
        self.assertEqual(self._log(), b"".join(answers))

    def test_says_why_it_cannot_connect(self) -> None:
        r, w = os.pipe()
        self.addCleanup(os.close, r)
        timer = threading.Timer(0.5, os.close, (w,))        # ends the wait
        out = io.StringIO()
        with mock.patch.object(console, "REPORT_AFTER", 0.1), \
             mock.patch.object(console, "open_port",
                               side_effect=serial.SerialException("[Errno 113] No route")), \
             redirect_stdout(out):
            timer.start()
            # pylint: disable-next=protected-access
            console._wait_for_connection("tcp://192.168.77.1", 0, r, poll_interval=0.05)
        self.assertEqual(out.getvalue().count("No route"), 1)
        self.assertNotIn("in use", out.getvalue())


@unittest.skipUnless(importlib.util.find_spec("PIL"), "Pillow is not installed")
class MkImage(unittest.TestCase):
    """mkimage.py"""

    def test_file_names(self) -> None:
        # A 1 x 1 image in a format that needs no library to write.
        for name in ("caf\u00e9.ppm".encode(), b"caf\xe9.ppm"):     # UTF-8, Latin-1
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                src = os.path.join(os.fsencode(tmp), name)
                with open(src, "wb") as f:
                    f.write(b"P6 1 1 255\n\xff\xff\xff")
                out = os.path.join(tmp, "o.c")
                r = subprocess.run([sys.executable, str(TOOLS / "mkimage.py"), src, out,
                                    "--width", "2", "--height", "1"],
                                   capture_output=True, timeout=60, check=False)
                self.assertEqual(r.returncode, 0, r.stderr.decode(errors="replace"))
                self.assertIn("0xFF, 0x00", Path(out).read_text(encoding="utf-8"))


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
        self.assertEqual((mm.data, mm.flash_used), (0x400, 0xA000))
        # The two scratch banks hold the core stacks, so they are never free.
        self.assertEqual((mm.sram_free, mm.core_stacks), (0x40000 - 0x3400, 0x2000))
        self.assertEqual(mm.symbols, {"FS RAM buffers": 0x1900, "TCB pool": 0x800})
        self.assertEqual(mm.flash_sections, {"text": 0x8000, "data": 0x400})

    def test_flash_ends_at_the_filesystem(self) -> None:
        path = self.dir / "x.map"
        path.write_text(MAP, encoding="utf-8")      # a map that does not say where
        self.assertEqual(mem_report.parse_map(path).flash_total, 0x200000)
        path.write_text(MAP + " 0x10100000    __picoos_fs_start = 0x10100000\n",
                        encoding="utf-8")
        self.assertEqual(mem_report.parse_map(path).flash_total, 0x100000)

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
