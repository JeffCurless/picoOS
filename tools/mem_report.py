#!/usr/bin/env python3
"""
mem_report.py — picoOS flash and SRAM usage report from linker map file.

Usage:
    python3 tools/mem_report.py                             # the newest map in builds/
    python3 tools/mem_report.py builds/pico_D/src/picoos_D-v0.6.3.elf.map
    python3 tools/mem_report.py --map path/to/foo.map       # named option
    python3 tools/mem_report.py --brief                     # one-line summary only
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

BUILDS = Path(__file__).resolve().parent.parent / "builds"

# SRAM totals (main RAM + SCRATCH_X + SCRATCH_Y) by chip, used to identify the
# chip from the total in the map.
_CHIP_SRAM = {
    "RP2040": 264 * 1024,   # 256 KB + 4 KB + 4 KB
    "RP2350": 520 * 1024,   # 512 KB + 4 KB + 4 KB
}

FLASH_ORIGIN = 0x10000000   # XIP base address, same on both chips
SRAM_ORIGIN = 0x20000000    # main RAM, same on both chips

OTHER = "SDK / other"

# Subsystem attribution: (substring_to_match, display_label)
# Matched in order; first match wins.
SUBSYSTEMS = [
    ("heap_memory", "Kernel heap"),
    ("framebuffer", "Display framebuffer"),
    ("fs_buffer",   "FS RAM buffers"),
    ("superblock_store", "FS RAM buffers"),
    (".table_store", "FS RAM buffers"),
    (".wchain",     "FS RAM buffers"),
    (".wnew",       "FS RAM buffers"),
    ("tcb_pool",    "TCB pool"),
    ("pcb_pool",    "PCB pool"),
    ("fd_table",    "VFS fd table"),
    ("dev_mounts",  "VFS mount table"),
]

# Flash section breakdown: (section_name, display_label)
# Matched against the exact top-level output section name.
FLASH_SECTIONS = [
    ("boot2",       ".boot2 (2nd-stage bootloader)"),
    ("text",        ".text  (code)"),
    ("rodata",      ".rodata (constants)"),
    ("binary_info", ".binary_info"),
    ("data",        ".data  (init'd globals, load image)"),
]


class MapError(Exception):
    """The file is not a linker map this script can read."""


@dataclass
class MemoryMap:
    """What the report needs from a map file; all sizes in bytes."""
    sram_total: int
    sram_free: int              # the C library heap: what nothing else uses
    core_stacks: int            # the scratch banks, after main RAM
    symbols: dict[str, int]     # SUBSYSTEMS label -> size
    flash_total: int            # room for the firmware
    flash_used: int
    flash_sections: dict[str, int]      # section name -> size

    @property
    def data(self) -> int:
        """Size of .data, which takes as much SRAM as flash."""
        return self.flash_sections.get("data", 0)


def chip_from_sram(total_sram: int) -> str:
    """Return the chip name whose canonical SRAM total best matches total_sram.

    Accepts a ±10 % tolerance to absorb minor linker-script variations.
    Returns 'Unknown' if no chip matches.
    """
    for name, canonical in _CHIP_SRAM.items():
        if abs(total_sram - canonical) <= canonical // 10:
            return name
    return "Unknown"


def label_for(symbol_name: str) -> str:
    """The report row that a symbol's size is added to."""
    for fragment, label in SUBSYSTEMS:
        if fragment in symbol_name:
            return label
    return OTHER


def parse_memory_config(lines: list[str]) -> tuple[int, int]:
    """The "Memory Configuration" table: (SRAM total, flash total)."""
    sram = flash = 0
    in_table = False
    for line in lines:
        stripped = line.strip()
        if stripped == "Memory Configuration":
            in_table = True
        elif stripped == "Linker script and memory map":
            break
        elif in_table:
            m = re.match(r'^(FLASH|RAM|SCRATCH_\w+)\s+0x[0-9a-fA-F]+\s+(0x[0-9a-fA-F]+)',
                         stripped)
            if m and m.group(1) == "FLASH":
                flash = int(m.group(2), 16)
            elif m:
                sram += int(m.group(2), 16)
    return sram, flash


def parse_flash_used(lines: list[str]) -> int:
    """Flash used, from the __flash_binary_end symbol.  It appears as either:
         "  0x1000f188   __flash_binary_end = ."
         "  0x10057320   PROVIDE (__flash_binary_end = .)"
    """
    end_re = re.compile(
        r'^\s+(0x1[0-9a-fA-F]+)\s+(?:PROVIDE\s*\(\s*)?__flash_binary_end')
    for line in lines:
        m = end_re.match(line)
        if m:
            return int(m.group(1), 16) - FLASH_ORIGIN
    return 0


def parse_fs_start(lines: list[str]) -> int:
    """Size of the flash before the filesystem, which is the room there is for
    the firmware: "0x10100000  __picoos_fs_start = 0x10100000".  0 for a map
    from before 0.6.4, which does not say."""
    for line in lines:
        m = re.match(r'^\s+(0x1[0-9a-fA-F]+)\s+__picoos_fs_start\b', line)
        if m:
            return int(m.group(1), 16) - FLASH_ORIGIN
    return 0


def parse_flash_sections(lines: list[str]) -> dict[str, int]:
    """Sizes of the top-level sections in flash: ".boot2  0x10000000  0x100".
    .data runs in SRAM and has its load address in flash:
    ".data  0x20000xxx  0xSIZE  load address 0x10xxxxxx"."""
    sizes: dict[str, int] = {}
    top_re = re.compile(r'^\.(\w+)\s+0x1[0-9a-fA-F]+\s+(0x[0-9a-fA-F]+)')
    data_re = re.compile(
        r'^\.data\s+0x[0-9a-fA-F]+\s+(0x[0-9a-fA-F]+)\s+load address\s+0x1[0-9a-fA-F]+')
    for line in lines:
        m = data_re.match(line)
        if m:
            sizes["data"] = int(m.group(1), 16)
            continue
        m = top_re.match(line)
        if m and m.group(1) != "data" and int(m.group(2), 16) > 0:
            sizes[m.group(1)] = int(m.group(2), 16)
    return sizes


def parse_symbol_address(lines: list[str], name: str) -> int:
    """Address of a symbol in SRAM that the linker script sets, such as
    "0x2003a7fc   __end__ = ."; 0 if the map does not have it."""
    for line in lines:
        m = re.match(rf'^\s+(0x2[0-9a-fA-F]+)\s+{name} = ', line)
        if m:
            return int(m.group(1), 16)
    return 0


def parse_symbols(lines: list[str]) -> dict[str, int]:
    """Total size per SUBSYSTEMS label.  A symbol has one of two forms:
         one line:   " .bss.NAME  0xADDR  0xSIZE  file.o"
         two lines:  " .bss.NAME\\n             0xADDR  0xSIZE  file.o"
    """
    sizes: dict[str, int] = {}
    one_line_re = re.compile(r'^\s+\.(\S+)\s+0x[0-9a-fA-F]+\s+(0x[0-9a-fA-F]+)\s+\S')
    name_only_re = re.compile(r'^\s+\.(\S+)\s*$')
    addr_only_re = re.compile(r'^\s+0x[0-9a-fA-F]+\s+(0x[0-9a-fA-F]+)\s+\S')

    def add(name: str, size: int) -> None:
        label = label_for(name)
        if "." in name and label != OTHER:
            sizes[label] = sizes.get(label, 0) + size

    pending: str | None = None      # a name whose address is on the next line
    for line in lines:
        if pending is not None:
            m = addr_only_re.match(line)
            if m:
                add(pending, int(m.group(1), 16))
            pending = None
            continue
        m = one_line_re.match(line)
        if m:
            add(m.group(1), int(m.group(2), 16))
            continue
        m = name_only_re.match(line)
        if m and "." in m.group(1):
            pending = m.group(1)
    return sizes


def parse_map(path: Path) -> MemoryMap:
    """Read a linker map.  Raises OSError, or MapError if it is not one."""
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    sram_total, flash_total = parse_memory_config(lines)
    flash_used = parse_flash_used(lines)
    end = parse_symbol_address(lines, "__end__")                # after the globals
    ram_end = parse_symbol_address(lines, "__StackLimit")       # of main RAM
    if not (sram_total and flash_total and flash_used and end and ram_end):
        raise MapError(f"{path} is not the linker map of a picoOS build")
    return MemoryMap(
        sram_total=sram_total,
        sram_free=ram_end - end,
        core_stacks=sram_total - (ram_end - SRAM_ORIGIN),
        symbols=parse_symbols(lines),
        flash_total=parse_fs_start(lines) or flash_total,
        flash_used=flash_used,
        flash_sections=parse_flash_sections(lines))


def newest_map() -> Path | None:
    """The map of the latest build, or None if nothing is built."""
    maps = list(BUILDS.glob("*/src/*.elf.map"))
    return max(maps, key=lambda p: p.stat().st_mtime) if maps else None


def fmt_row(label: str, size: int, total: int) -> str:
    """One line of a table."""
    kb  = size / 1024
    pct = 100.0 * size / total if total else 0.0
    return f"  {label:<32} {size:>8}   {kb:>7.1f}   {pct:>6.1f} %"


def print_table(title: str, total: int, used: int, rows: list[tuple[str, int]],
                free_label: str = "FREE") -> None:
    """Print the rows that are not empty, then what is used and free."""
    sep = "-" * 60
    print(f"\n{title:<18}: {total} bytes ({total // 1024} KB)")
    print(sep)
    print(f"  {'Region':<32} {'Bytes':>8}   {'KB':>7}   {'% of total':>10}")
    print(sep)
    for label, size in rows:
        if size > 0:
            print(fmt_row(label, size, total))
    print(sep)
    print(fmt_row("TOTAL USED", used, total))
    print(fmt_row(free_label, total - used, total))


def report_brief(mm: MemoryMap) -> None:
    """Print the one-line summary."""
    sram_used = mm.sram_total - mm.sram_free
    print(f"[{chip_from_sram(mm.sram_total)}]  "
          f"Flash: {mm.flash_used / 1024:.1f} / {mm.flash_total / 1024:.1f} KB used "
          f"({100.0 * mm.flash_used / mm.flash_total:.1f} %)  |  "
          f"SRAM: {sram_used / 1024:.1f} / {mm.sram_total / 1024:.1f} KB used "
          f"({100.0 * sram_used / mm.sram_total:.1f} %)")


def report(path: Path, mm: MemoryMap) -> None:
    """Print the flash and SRAM tables."""
    print(f"\npicoOS memory report — {path}")
    print(f"Chip              : {chip_from_sram(mm.sram_total)}")

    rows = [(label, mm.flash_sections.get(name, 0)) for name, label in FLASH_SECTIONS]
    rest = mm.flash_used - sum(size for _, size in rows)
    rows.append(("SDK / other (firmware, WiFi, ...)", rest))
    print_table("Flash for firmware", mm.flash_total, mm.flash_used, rows)

    labels = dict.fromkeys(label for _, label in SUBSYSTEMS)    # once each, in order
    rows = [(label, mm.symbols.get(label, 0)) for label in labels]
    rows.append((".data (init'd globals)", mm.data))
    rows.append(("Core stacks (scratch banks)", mm.core_stacks))
    used = mm.sram_total - mm.sram_free
    rows.append((OTHER, used - sum(size for _, size in rows)))
    print_table("SRAM total", mm.sram_total, used, rows, "FREE (C library heap)")
    print()


def main() -> int:
    """Returns the exit status: 1 if there is no map to report on."""
    parser = argparse.ArgumentParser(
        description="Report picoOS flash and SRAM usage from a linker map file."
    )
    parser.add_argument(
        "mapfile", nargs="?", metavar="MAP", type=Path,
        help="path to the .elf.map file (positional)"
    )
    parser.add_argument(
        "--map", default=None, metavar="PATH", type=Path,
        help="path to the .elf.map file (default: the newest one in builds/)"
    )
    parser.add_argument(
        "--brief", action="store_true",
        help="print a single summary line instead of the full table"
    )
    args = parser.parse_args()

    path: Path | None = args.mapfile or args.map
    if path is None:
        path = newest_map()
        if path is None:
            print("error: no map file in builds/ — run ./build first, or name one",
                  file=sys.stderr)
            return 1
        print(f"using {path}", file=sys.stderr)
    try:
        mm = parse_map(path)
    except (OSError, MapError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    if args.brief:
        report_brief(mm)
    else:
        report(path, mm)
    return 0


if __name__ == "__main__":
    sys.exit(main())
