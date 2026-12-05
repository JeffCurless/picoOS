#!/usr/bin/env python3
"""
picoOS Console — Host-side terminal companion
===================================================
Connects to a Raspberry Pi Pico running picoOS over USB serial (CDC).

Usage
-----
  python3 console.py                        # auto-detect Pico, interactive
  python3 console.py --port /dev/ttyACM0   # use a specific port
  python3 console.py --baud 115200         # override baud rate (default 115200)
  python3 console.py --log output.log      # tee all console output to a file
                                           # (with --upload: the board's answers)
  python3 console.py --upload FILE DEST    # upload a text file to the Pico filesystem
                                           # (exit status 0 = stored, 1 = not)
  python3 console.py --help

Key bindings (interactive mode)
--------------------------------
  Ctrl-C  — exit
  Any other key/line — sent directly to the Pico shell

Dependencies
------------
  pip install pyserial
"""

from __future__ import annotations

import argparse
import codecs
import sys
import os
import re
import select
import socket
import threading
import time
import tty
import termios
from typing import Union

try:
    import serial
    import serial.tools.list_ports
except ImportError:
    print("ERROR: pyserial is not installed.")
    print("       Install it with:  pip install pyserial")
    sys.exit(1)


# ---------------------------------------------------------------------------
# Constants
# ---------------------------------------------------------------------------

PICO_USB_VID  = 0x2E8A   # Raspberry Pi
PICO_USB_PIDS = {
    0x000A,   # Pico / Pico W  (RP2040) — SDK CDC
    0x0009,   # Pico 2 / Pico 2 W  (RP2350) — SDK CDC
    0x000F,   # Pico 2  (RP2350) — MicroPython CDC
}

DEFAULT_BAUD = 115200


# ---------------------------------------------------------------------------
# Port detection
# ---------------------------------------------------------------------------

def find_pico_port() -> str | None:
    """Scan connected serial ports and return the first one that looks like
    a Raspberry Pi Pico USB CDC device.  Returns None if not found."""
    ports = list(serial.tools.list_ports.comports())
    for port in ports:
        if port.vid == PICO_USB_VID and port.pid in PICO_USB_PIDS:
            return port.device
    # Fall back to the description, but only for a port that does not say
    # what it is: a debug probe ("Picoprobe") has "pico" in its name too.
    for port in ports:
        desc = (port.description or "").lower()
        if port.vid is None and ("pico" in desc or "rp2040" in desc or "rp2350" in desc):
            return port.device
    return None


def list_serial_ports() -> None:
    """Print all detected serial ports."""
    ports = list(serial.tools.list_ports.comports())
    if not ports:
        print("No serial ports detected.")
        return
    print(f"{'Device':<20} {'VID:PID':<12} Description")
    print("-" * 70)
    for p in ports:
        vid_pid = ""
        if p.vid is not None and p.pid is not None:
            vid_pid = f"{p.vid:04X}:{p.pid:04X}"
        print(f"{p.device:<20} {vid_pid:<12} {p.description or ''}")


def _port_busy(e: Exception) -> bool:
    """True if a serial open failed because another process holds the port
    (flock from exclusive=True, or TIOCEXCL)."""
    msg = str(e)
    # \b: 111 (connection refused) and 113 (no route) are not 11.
    return "exclusively lock" in msg or re.search(r"Errno (11|16)\b", msg) is not None


# ---------------------------------------------------------------------------
# WiFi: the shell over TCP (src/kernel/netcon.h)
# ---------------------------------------------------------------------------

NETCON_PORT = 7777
TCP_PREFIX  = "tcp://"          # how --host is passed around as a "port"


# Probe an idle connection as the board does (netcon.c), so a board that was
# reset or switched off is noticed in about 15 s, not when something is typed.
KEEPALIVE_IDLE_S     = 5
KEEPALIVE_INTERVAL_S = 3
KEEPALIVE_COUNT      = 3


def keepalive(sock: socket.socket) -> None:
    """Turn on TCP keepalive with the times above, where the system has them."""
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
    # Linux names; macOS calls the first one TCP_KEEPALIVE.
    idle = getattr(socket, "TCP_KEEPIDLE", getattr(socket, "TCP_KEEPALIVE", None))
    for opt, value in ((idle, KEEPALIVE_IDLE_S),
                       (getattr(socket, "TCP_KEEPINTVL", None), KEEPALIVE_INTERVAL_S),
                       (getattr(socket, "TCP_KEEPCNT", None), KEEPALIVE_COUNT)):
        if opt is not None:
            sock.setsockopt(socket.IPPROTO_TCP, opt, value)


class TcpSerial:
    """The parts of serial.Serial this program uses, over a TCP connection."""

    def __init__(self, url: str, timeout: float = 0.1):
        self.port = url
        self._timeout = timeout
        self._buf = b""
        try:
            self._sock = socket.create_connection(
                (url[len(TCP_PREFIX):], NETCON_PORT), 3)
        except OSError as e:
            raise serial.SerialException(str(e)) from e
        self._sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        keepalive(self._sock)

    def _fill(self, timeout: float) -> None:
        try:
            if select.select([self._sock], [], [], timeout)[0]:
                data = self._sock.recv(4096)
                if not data:
                    raise OSError("connection closed")
                self._buf += data
        except (OSError, ValueError) as e:
            raise serial.SerialException(str(e)) from e

    @property
    def in_waiting(self) -> int:
        """Bytes that read() can return at once."""
        if not self._buf:
            self._fill(0)
        return len(self._buf)

    def read(self, size: int = 1) -> bytes:
        """Up to size bytes; empty if none arrive within the timeout."""
        if not self._buf:
            self._fill(self._timeout)
        data, self._buf = self._buf[:size], self._buf[size:]
        return data

    def write(self, data: bytes) -> None:
        """Send all of data."""
        try:
            self._sock.sendall(data)
        except OSError as e:
            raise serial.SerialException(str(e)) from e

    def flush(self) -> None:
        """Nothing to do: write() has handed everything to the network."""

    def reset_input_buffer(self) -> None:
        """Drop what has arrived and was not read."""
        while self.in_waiting:
            self._buf = b""

    def close(self) -> None:
        """Close the connection."""
        self._sock.close()


Connection = Union[serial.Serial, TcpSerial]


def open_port(port: str, baud: int) -> Connection:
    """Open a serial device, or a tcp:// address.  Raises SerialException."""
    if port.startswith(TCP_PREFIX):
        return TcpSerial(port)
    # exclusive=True takes an flock on the device so a second console (another
    # terminal, another checkout) can't open the same port and silently steal
    # half the output.
    return serial.Serial(port, baud, timeout=0.1, exclusive=True)


def send(ser: Connection, data: bytes) -> None:
    """Write data and wait until it is sent.  Raises SerialException if the
    port is gone; pyserial's own flush() raises termios.error for that."""
    try:
        ser.write(data)
        ser.flush()
    except termios.error as e:
        raise serial.SerialException(f"write failed: {e}") from e


def utf8_decoder() -> codecs.IncrementalDecoder:
    """A decoder that keeps the start of a character until the rest arrives."""
    return codecs.getincrementaldecoder("utf-8")(errors="replace")


# ---------------------------------------------------------------------------
# Log file helper
# ---------------------------------------------------------------------------

class Tee:
    """The --log file: each write reaches the disk at once."""

    def __init__(self, path: str):
        # Open for as long as the Tee is; close() closes it.
        self._file = open(path, "ab")  # pylint: disable=consider-using-with

    def write(self, data: bytes) -> None:
        """Append data to the file."""
        self._file.write(data)
        self._file.flush()

    def close(self) -> None:
        """Close the file."""
        self._file.close()


# ---------------------------------------------------------------------------
# Background reader thread
# ---------------------------------------------------------------------------

def reader_thread(ser: Connection, tee: Tee | None, stop_event: threading.Event,
                  disconnected: threading.Event | None = None) -> None:
    """Continuously read bytes from the serial port and print them to stdout.
    Also writes to the log file if a Tee is provided.
    Sets *disconnected* when it ends, whatever the reason, so that the main
    thread never waits for a reader that is gone.

    Uses ser.read(ser.in_waiting or 1) which blocks up to ser.timeout seconds
    when no data is queued.  This is more reliable than polling in_waiting
    because some CDC implementations (e.g. RP2350) may not pre-populate
    in_waiting before the first read call.
    """
    decoder = utf8_decoder()
    try:
        while not stop_event.is_set():
            data = ser.read(ser.in_waiting or 1)
            if data:
                sys.stdout.write(decoder.decode(data))
                sys.stdout.flush()
                if tee:
                    tee.write(data)
    except (OSError, TypeError, ValueError, termios.error):
        pass    # the port is gone, or was closed while we read from it
    finally:
        if disconnected:
            disconnected.set()


# ---------------------------------------------------------------------------
# Interactive mode
# ---------------------------------------------------------------------------

REPORT_AFTER = 2.0      # seconds without a connection before we say why


def _read_key(fd: int) -> bytes:
    """One byte from the raw terminal, or b"" for "stop": Ctrl-C, or the
    terminal is gone.  A terminal that is gone always reads as ready, so a
    caller that carried on would loop at full speed."""
    try:
        ch = os.read(fd, 1)
    except OSError:
        return b""
    return b"" if ch == b"\x03" else ch


def _wait_for_connection(port: str | None, baud: int, stdin_fd: int,
                         poll_interval: float = 0.5) -> Connection | None:
    """Block until the Pico port is available, then return it open.

    Returns None if the user presses Ctrl-C (\\x03) while waiting, or if the
    terminal is gone.
    Uses select() directly on the raw stdin fd so Ctrl-C is detected even
    in raw terminal mode, where SIGINT is suppressed.
    """
    started  = time.monotonic()
    reported = set()            # the reasons already shown
    while True:
        p = port or find_pico_port()
        if p:
            try:
                ser = open_port(p, baud)
                # Brief settle for the CDC stack — do NOT reset_input_buffer()
                # here because the Pico may already be sending its boot banner
                # and we would silently discard it.
                time.sleep(0.05)
                return ser
            except serial.SerialException as e:
                busy = _port_busy(e)
                why = (f"{p} is in use by another process (another console?)" if busy
                       else f"Cannot connect to {p}: {e}")
                # Other errors are normal for a moment while a board restarts.
                if why not in reported and (busy or time.monotonic() - started > REPORT_AFTER):
                    sys.stdout.write(f"\r\n[console] {why} — waiting...\r\n")
                    sys.stdout.flush()
                    reported.add(why)
        # Poll in short bursts so stdin (Ctrl-C) is checked every 0.1 s.
        deadline = time.monotonic() + poll_interval
        while time.monotonic() < deadline:
            remaining = deadline - time.monotonic()
            r, _, _ = select.select([stdin_fd], [], [], min(remaining, 0.1))
            if r and not _read_key(stdin_fd):
                return None


def _forward_keys(fd: int, ser: Connection, disconnected: threading.Event,
                  debug: bool) -> bool:
    """Send what is typed until the user quits (True) or the port goes away
    (False).  The log gets it from the shell's echo."""
    while not disconnected.is_set():
        r, _, _ = select.select([fd], [], [], 0.2)
        if not r:
            continue
        ch = _read_key(fd)
        if not ch:
            return True
        # Map bare \n → \r so the Pico shell sees Enter correctly.
        if ch == b'\n':
            ch = b'\r'
        try:
            if debug:
                sys.stderr.write(f"[tx] {ch!r}\r\n")
                sys.stderr.flush()
            send(ser, ch)
        except serial.SerialException:
            break
    return False


def interactive_mode(port: str | None, baud: int, tee: Tee | None,
                     debug: bool = False) -> None:
    """Forward keystrokes to the Pico in raw terminal mode.

    Automatically reconnects when the Pico reboots or is briefly unplugged.
    Ctrl-C exits entirely.

    All stdin reads use os.read(fd, 1) on the raw file descriptor to bypass
    Python's BufferedReader, which can interfere with select() in raw mode.
    """
    fd = sys.stdin.fileno()
    old_settings = termios.tcgetattr(fd)

    try:
        tty.setraw(fd)

        while True:  # outer reconnect loop
            ser = _wait_for_connection(port, baud, fd)
            if ser is None:  # Ctrl-C pressed during reconnect wait
                break
            sys.stdout.write(f"\r\n[console] Connected ({ser.port}).  "
                             "Press Ctrl-C to exit.\r\n")
            sys.stdout.flush()

            disconnected = threading.Event()
            stop_event   = threading.Event()
            t = threading.Thread(target=reader_thread,
                                 args=(ser, tee, stop_event, disconnected),
                                 daemon=True)
            t.start()

            user_quit = _forward_keys(fd, ser, disconnected, debug)

            stop_event.set()
            t.join(timeout=1.0)
            ser.close()

            if user_quit:
                break

            sys.stdout.write("\r\n[console] Pico disconnected — "
                             "waiting for reconnect...\r\n")
            sys.stdout.flush()

    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, old_settings)
        sys.stdout.write("\r\n[console] Disconnected.\r\n")


# ---------------------------------------------------------------------------
# Upload mode
# ---------------------------------------------------------------------------

PROMPT       = "pico> "
LINE_MAX     = 127      # SHELL_LINE_MAX - 1: the shell ignores the rest
NAME_MAX     = 15       # FS_NAME_MAX - 1
FILE_MAX     = 4096     # FS_MAX_FILE_DATA
STEP_TIMEOUT = 10.0     # seconds for one answer from the shell


class UploadError(Exception):
    """The upload cannot start, or the board did not answer as expected."""


def _upload_lines(content: bytes, remote_name: str) -> list[str]:
    """Check that the shell can store this file unchanged, and split it into
    lines.  The shell drops what it cannot take without saying so."""
    if not 1 <= len(remote_name) <= NAME_MAX or \
            not all("!" <= c <= "~" for c in remote_name):
        raise UploadError(f"the name '{remote_name}' must be 1-{NAME_MAX} "
                          "plain characters, with no spaces")
    try:
        text = content.decode("ascii")
    except UnicodeDecodeError as e:
        n = content.count(b"\n", 0, e.start) + 1
        raise UploadError(f"line {n}: only plain ASCII text can be uploaded") from e

    lines = text.replace("\r\n", "\n").split("\n")
    if lines[-1] == "":
        lines.pop()             # the newline that ends the last line
    for n, line in enumerate(lines, 1):
        if "\t" in line:
            raise UploadError(f"line {n}: has a tab, which the shell drops; use spaces")
        if not all(" " <= c <= "~" for c in line):
            raise UploadError(f"line {n}: has a control character")
        if len(line) > LINE_MAX:
            raise UploadError(f"line {n}: is {len(line)} characters long; "
                              f"the most is {LINE_MAX}")
        if line == ".":
            raise UploadError(f"line {n}: a '.' alone ends the file on the board")
    size = sum(len(line) + 1 for line in lines)
    if size > FILE_MAX:
        raise UploadError(f"the file needs {size} bytes; the most is {FILE_MAX}")
    return lines


class _Shell:
    """Sends lines to the shell, each only after the answer to the last one."""

    def __init__(self, ser: Connection, tee: Tee | None = None):
        self.ser = ser
        self.tee = tee          # gets everything the board sends
        self.decoder = utf8_decoder()
        self.buf = ""           # received, not used yet (no CRs)

    def send(self, text: str) -> None:
        """Send text as it is; end a line with \\r."""
        send(self.ser, text.encode("ascii"))

    def wait(self, pattern: str, what: str, timeout: float = STEP_TIMEOUT) -> re.Match[str]:
        """Wait for pattern; drop everything up to its end."""
        deadline = time.monotonic() + timeout
        while True:
            m = re.search(pattern, self.buf)
            if m:
                self.buf = self.buf[m.end():]
                return m
            if time.monotonic() >= deadline:
                raise UploadError(f"no answer from the shell ({what})")
            data = self.ser.read(self.ser.in_waiting or 1)
            if self.tee:
                self.tee.write(data)
            self.buf += self.decoder.decode(data).replace("\r", "")

    def sync(self) -> None:
        """Get to an idle prompt.  Erase what may be half typed, then send a
        word that is no command: its error shows that the shell, and not an
        app or an unfinished `fs write`, reads what we send."""
        for attempt in range(5):        # the board may still be starting
            word = f"upload{os.getpid()}-{attempt}"
            self.send("\b" * LINE_MAX + word + "\r")
            try:
                self.wait(rf"Unknown command: '{word}'[^\n]*\n(?:.*\n)*?{PROMPT}",
                          "is it at the pico> prompt?", 2.0)
                return
            except UploadError:
                if attempt == 4:
                    raise


def _upload(sh: _Shell, lines: list[str], name: str) -> int:
    """Write the file and return its size as the board reports it."""
    sh.sync()
    sh.send(f"fs write {name}\r")
    # A line that starts with "> " asks for text.  "pico> " instead means that
    # fs write has ended: text sent now would run as commands.
    answer = rf"\n((?:.*\n)*?)(> |{PROMPT})"
    m = sh.wait(answer, "fs write")
    open_ = m.group(2) == "> "
    try:
        for n, line in enumerate(lines, 1):
            if not open_:
                break
            sh.send(line + "\r")
            m = sh.wait(answer, f"line {n}")
            open_ = m.group(2) == "> "
        if not open_:
            raise UploadError("the board refused: " + (m.group(1).strip() or "fs write ended"))
        sh.send(".\r")
        open_ = False
        m = sh.wait(answer, "end of file")
    finally:
        if open_:                       # Ctrl-C or no answer: close the file
            try:
                sh.send("\b" * LINE_MAX + ".\r")
            except serial.SerialException:
                pass
    wrote = re.search(r"fs write: wrote (\d+) bytes", m.group(1))
    if not wrote:
        raise UploadError("the board could not save it: " + m.group(1).strip())
    return int(wrote.group(1))


def upload_file(ser: Connection, local_path: str, remote_name: str,
                tee: Tee | None = None) -> bool:
    """Upload a local text file to the Pico filesystem with `fs write`.
    Returns True only if the board reports that it stored every byte."""
    remote_name = os.path.basename(remote_name)
    try:
        with open(local_path, "rb") as f:
            lines = _upload_lines(f.read(), remote_name)
        size = sum(len(line) + 1 for line in lines)
        print(f"[upload] Uploading '{local_path}' -> '{remote_name}' "
              f"({len(lines)} lines, {size} bytes)...")
        stored = _upload(_Shell(ser, tee), lines, remote_name)
        if stored != size:
            raise UploadError(f"the board stored {stored} bytes, not {size}")
    except (UploadError, OSError) as e:   # SerialException is an OSError
        print(f"[upload] ERROR: {e}")
        return False
    except KeyboardInterrupt:
        print("\n[upload] Stopped: the file on the board is incomplete.")
        return False
    print("[upload] Done.")
    return True


# ---------------------------------------------------------------------------
# Connection helper
# ---------------------------------------------------------------------------

def open_connection(port: str | None, baud: int) -> Connection:
    """Open a serial connection to the Pico, auto-detecting the port if
    port is None.  Exits the program on failure."""
    if port is None:
        port = find_pico_port()
        if port is None:
            print("ERROR: No Raspberry Pi Pico found.")
            print("       Connect a Pico running picoOS and try again,")
            print("       or specify the port with --port /dev/ttyXXX")
            print()
            list_serial_ports()
            sys.exit(1)
        print(f"[console] Auto-detected Pico at {port}")
    else:
        print(f"[console] Using port {port}")

    try:
        ser = open_port(port, baud)
    except serial.SerialException as e:
        if _port_busy(e):
            print(f"ERROR: {port} is in use by another process "
                  "(another console.py?).  Close it and try again.")
        else:
            print(f"ERROR: Cannot open {port}: {e}")
        sys.exit(1)

    print(f"[console] Port {port} opened at {baud} baud")

    # Brief settle for the CDC stack.
    time.sleep(0.05)

    return ser


# ---------------------------------------------------------------------------
# Device info
# ---------------------------------------------------------------------------

def print_device_info(port_device: str | None) -> None:
    """Print info about the device on the given port, if USB knows it."""
    ports = list(serial.tools.list_ports.comports())
    for p in ports:
        if p.device == port_device:
            print("[console] Device info:")
            print(f"           Port        : {p.device}")
            print(f"           Description : {p.description}")
            if p.vid is not None:
                print(f"           VID:PID     : {p.vid:04X}:{p.pid:04X}")
            if p.manufacturer:
                print(f"           Manufacturer: {p.manufacturer}")
            if p.serial_number:
                print(f"           Serial      : {p.serial_number}")
            return


# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------

def build_arg_parser() -> argparse.ArgumentParser:
    """The command line; see the top of this file."""
    parser = argparse.ArgumentParser(
        description="picoOS Console — host-side terminal companion",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    parser.add_argument(
        "--port", "-p",
        metavar="PORT",
        default=None,
        help="Serial port device (e.g. /dev/ttyACM0, COM3).  "
             "Auto-detected if not specified.",
    )
    parser.add_argument(
        "--host",
        metavar="ADDRESS",
        default=None,
        help="Connect over WiFi instead, to a board running its own network "
             "(shell command: wifi ap).  Its address is 192.168.77.1.",
    )
    parser.add_argument(
        "--baud", "-b",
        metavar="BAUD",
        type=int,
        default=DEFAULT_BAUD,
        help=f"Baud rate (default: {DEFAULT_BAUD}).",
    )
    parser.add_argument(
        "--log", "-l",
        metavar="LOGFILE",
        default=None,
        help="Tee all console output to this file.",
    )
    parser.add_argument(
        "--upload", "-u",
        metavar=("FILE", "DEST"),
        nargs=2,
        help="Upload FILE to the Pico filesystem as DEST.",
    )
    parser.add_argument(
        "--list-ports",
        action="store_true",
        help="List all detected serial ports and exit.",
    )
    parser.add_argument(
        "--debug",
        action="store_true",
        help="Print each transmitted byte to stderr (for diagnosing input issues).",
    )
    return parser


# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------

def main() -> int:
    """Returns the exit status: 1 if an upload failed or nothing could start."""
    parser = build_arg_parser()
    args = parser.parse_args()
    if args.host:
        if args.port:
            parser.error("use --host or --port, not both")
        args.port = TCP_PREFIX + args.host

    if args.list_ports:
        list_serial_ports()
        return 0

    if not args.upload and not sys.stdin.isatty():
        print("ERROR: the interactive console needs a terminal as its input.",
              file=sys.stderr)
        return 1

    tee = None
    if args.log:
        tee = Tee(args.log)
        print(f"[console] Logging to '{args.log}'")

    try:
        if args.upload:
            ser = open_connection(args.port, args.baud)
            print_device_info(ser.port)
            try:
                local_file, remote_name = args.upload
                return 0 if upload_file(ser, local_file, remote_name, tee) else 1
            finally:
                ser.close()
        else:
            interactive_mode(args.port, args.baud, tee, debug=args.debug)
    finally:
        if tee:
            tee.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
