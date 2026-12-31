#!/usr/bin/env python3
"""Typeset the picoOS book as a print-ready PDF with LaTeX.

Usage:  python3 docs/book/build_pdf.py [--paper letter|6x9-letter] [--tex-only]

Reads learning-operating-systems-with-picoos.md, converts it to LaTeX, and
compiles it with LuaLaTeX and makeindex. The PDF has a title page, a table
of contents and an index, both with page numbers, running heads, and margins
set for two-sided printing and binding. The index uses the same terms as the
Markdown index (INDEX_TERMS in build_toc_index.py); each term is indexed at
its first mention in every section that build_toc_index.py cites.

Output:  learning-operating-systems-with-picoos[-6x9-letter].pdf next to this
script. Intermediate files go to latex/ (safe to delete).

The converter handles only the Markdown this book uses: headings, paragraphs,
**bold**, *italic*, `code`, links, bullet and numbered lists (nested by
indentation), pipe tables, fenced code blocks and the one figure.
"""

from __future__ import annotations

import argparse
import datetime
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Callable, Dict, List, Tuple

# Reuse the Markdown tooling so the two indexes cannot drift apart.
import build_toc_index as toc

HERE = Path(__file__).resolve().parent
OUT_DIR = HERE / "latex"
STEM = "learning-operating-systems-with-picoos"
CMAKE = HERE.parent.parent / "src" / "CMakeLists.txt"

# Page geometry per paper size. inner > outer leaves room for the binding.
GEOMETRY_6X9 = ("paperwidth=6in, paperheight=9in, inner=0.8in, outer=0.55in, "
                "top=0.75in, bottom=0.8in")
PAPERS = {
    "letter": "letterpaper, inner=1.1in, outer=0.85in, top=1in, bottom=1in",
    "6x9-letter": GEOMETRY_6X9,
}
BASE_FONT = {"letter": "11pt", "6x9-letter": "10pt"}

# 6x9-letter: the same 6 x 9 in pages, centred on US Letter, with marks at
# each corner for cutting them out.  Units are bp (1/72 in).  The 6 x 9 page
# sits 90 bp from the left and right edges and 72 bp from the top and bottom.
#   crop marks   on the lines of the trim edge (the 6 x 9 page)
#   bleed marks  on the lines of the bleed edge, 1/8 in (9 bp) outside it
# Both start 18 bp out from the trim corner, outside the bleed, and are 36 bp
# long, so they never print on the page itself.  The PDF also records
# TrimBox and BleedBox, which print-shop software reads.
MARKS = {"6x9-letter": r"""
\usepackage[letter, center, luatex]{crop}
\makeatletter
\newcommand*\picoosmark[2]{% #1, #2 = +1 or -1: direction of x and y away from the page
  \begin{picture}(0,0)\unitlength1bp
    \linethickness{0.25bp}%
    \put(\numexpr18*#1\relax,0){\line(#1,0){36}}%           crop, horizontal
    \put(0,\numexpr18*#2\relax){\line(0,#2){36}}%           crop, vertical
    \put(\numexpr18*#1\relax,\numexpr9*#2\relax){\line(#1,0){36}}% bleed, horizontal
    \put(\numexpr9*#1\relax,\numexpr18*#2\relax){\line(0,#2){36}}% bleed, vertical
  \end{picture}}
\newcommand*\picoosUL{\picoosmark{-1}{1}}
\newcommand*\picoosUR{\picoosmark{1}{1}}
\newcommand*\picoosLL{\picoosmark{-1}{-1}}
\newcommand*\picoosLR{\picoosmark{1}{-1}}
\cropdef[\relax]\picoosUL\picoosUR\picoosLL\picoosLR{picoos}
\makeatother
\crop[picoos]
\pdfvariable pageattr{/TrimBox [90 72 522 720] /BleedBox [81 63 531 729]}
"""}

# Section id -> {line number, or START for the section's start: index labels}
IndexPlan = Dict[str, Dict[int, List[str]]]
START = -1
# The \index commands for a line of the section being rendered.
Marks = Callable[[int], str]
Row = Tuple[int, List[str]]             # a table row: line number, cells

# ---------------------------------------------------------------------------
# Inline Markdown -> LaTeX
# ---------------------------------------------------------------------------

_TEX_SPECIAL = {
    "\\": r"\textbackslash{}", "{": r"\{", "}": r"\}", "$": r"\$",
    "&": r"\&", "#": r"\#", "^": r"\textasciicircum{}", "_": r"\_",
    "%": r"\%", "~": r"\textasciitilde{}",
}


def tex_escape(s: str) -> str:
    """Escape the characters that mean something to LaTeX."""
    return "".join(_TEX_SPECIAL.get(c, c) for c in s)


def code_escape(s: str) -> str:
    """Escape text for \\code{}, allowing line breaks after _ / . in names."""
    out = []
    for c in s:
        out.append(_TEX_SPECIAL.get(c, c))
        if c in "_/" or (c == "." and len(s) > 12):
            out.append(r"\allowbreak{}")
    return "".join(out)


def smart_quotes(s: str) -> str:
    """Turn straight quotes into opening and closing ones."""
    s = re.sub(r'(^|[\s(\[{—–-])"', "\\1\u201c", s)
    s = s.replace('"', "\u201d")
    s = re.sub(r"(^|[\s(\[{—–-])'", "\\1\u2018", s)
    return s.replace("'", "\u2019")


def md_inline(s: str) -> str:
    """Convert one line of inline Markdown to LaTeX."""
    slots: list[str] = []

    def keep(tex: str) -> str:
        slots.append(tex)
        return f"\x00{len(slots) - 1}\x00"

    s = re.sub(r"`([^`]+)`", lambda m: keep(r"\code{" + code_escape(m.group(1)) + "}"), s)

    def link(m: re.Match[str]) -> str:
        return keep(r"\href{" + m.group(2).replace("%", r"\%").replace("#", r"\#")
                    + "}{" + emphasis(smart_quotes(tex_escape(m.group(1)))) + "}")

    s = re.sub(r"\[([^\]]+)\]\(([^)\s]+)\)", link, s)
    s = re.sub(r"\\([\\`*_{}\[\]()#+\-.!~|<>])", lambda m: keep(tex_escape(m.group(1))), s)
    s = emphasis(smart_quotes(tex_escape(s)))
    while "\x00" in s:
        s = re.sub(r"\x00(\d+)\x00", lambda m: slots[int(m.group(1))], s)
    return s


def emphasis(s: str) -> str:
    """Convert **bold** and *italic*."""
    s = re.sub(r"\*\*(.+?)\*\*", r"\\textbf{\1}", s)
    return re.sub(r"(?<![\w*])\*(?!\s)(.+?)(?<!\s)\*(?![\w*])", r"\\emph{\1}", s)


def plain(s: str) -> str:
    """A heading as plain text, for PDF bookmarks."""
    s = re.sub(r"\\(.)", r"\1", s).replace("`", "")
    return tex_escape(s)


def heading(cmd: str, title: str) -> str:
    """A \\chapter or \\section with a plain title for the PDF bookmarks."""
    return f"\\{cmd}{{\\texorpdfstring{{{md_inline(title)}}}{{{plain(title)}}}}}"


# ---------------------------------------------------------------------------
# Index entries
# ---------------------------------------------------------------------------

def mi_quote(s: str) -> str:
    """Quote makeindex's special characters."""
    return re.sub(r'([!@|"])', r'"\1', s)


def index_cmd(label: str) -> str:
    """The \\index command for a term."""
    key = toc.index_sort_key(label) or label
    return r"\index{" + mi_quote(key) + "@" + mi_quote(md_inline(label)) + "}"


def plan_index(sections: list[toc.Section]) -> IndexPlan:
    """Decide on which line of which section each index term goes.

    A searched term is placed on the first body line that matches (the
    section start if only the title matched). A term with a fixed list of
    sections is placed at the start of each of them.
    """
    plan: IndexPlan = {}

    def add(sid: str, where: int, label: str) -> None:
        plan.setdefault(sid, {}).setdefault(where, []).append(label)

    for label, pattern, fixed in toc.INDEX_TERMS:
        if fixed:
            for s in sections:
                if s.sid in fixed:
                    add(s.sid, START, label)
            continue
        rx = re.compile(pattern or "", re.I)
        for s in sections:
            if s.sid in toc.NO_SEARCH:
                continue
            where = next((i for i, l in enumerate(s.body) if rx.search(l)), None)
            if where is not None:
                add(s.sid, where, label)
            elif rx.search(s.title):
                add(s.sid, START, label)
    return plan


# ---------------------------------------------------------------------------
# Block Markdown -> LaTeX
# ---------------------------------------------------------------------------

ITEM_RX = re.compile(r"^(\s*)([-*]|\d+\.)\s+(.*)$")


def split_row(line: str) -> list[str]:
    """Split a pipe-table row, ignoring | inside `code`."""
    cells, cur, in_code = [], "", False
    for c in line.strip().strip("|"):
        if c == "`":
            in_code = not in_code
        if c == "|" and not in_code:
            cells.append(cur.strip())
            cur = ""
        else:
            cur += c
    cells.append(cur.strip())
    return cells


def render_table(rows: list[Row], marks: Marks) -> list[str]:
    """Render a table whose second row is the rule.

    Index entries for the rows are placed just before the table: inside a
    cell, \\index is written differently than in running text, so makeindex
    would list the same term twice.
    """
    header, body = rows[0], rows[2:]
    ncol = len(header[1])
    width = [max(len(re.sub(r"[`*\\]", "", r[1][c])) for r in [header] + body
                 if c < len(r[1])) for c in range(ncol)]
    spec = ["l" if w <= 20 else "Y" for w in width]
    if "Y" not in spec:
        spec[width.index(max(width))] = "Y"

    def row(cells: list[str], bold: bool = False) -> str:
        cells = cells + [""] * (ncol - len(cells))
        tex = [md_inline(c) for c in cells]
        if bold:
            tex = [r"\textbf{" + t + "}" if t else t for t in tex]
        return " & ".join(tex) + r" \\"

    pre = "".join(marks(n) for n, _ in rows)
    out = [pre + "%"] if pre else []
    out += [r"\begin{small}", r"\begin{xltabular}{\linewidth}{@{}"
           + " ".join(spec) + "@{}}", r"\toprule", row(header[1], bold=True),
           r"\midrule", r"\endhead", r"\bottomrule", r"\endlastfoot"]
    out += [row(cells) for _, cells in body]
    out += [r"\end{xltabular}", r"\end{small}", ""]
    return out




def thread_states_tikz() -> list[str]:
    """The thread-state diagram of section 4.5, redrawn from thread-states.svg
    in TikZ, in the style of fs_layout_tikz(): points at final size, square
    boxes, the state that runs shaded, small grey notes beside their lines."""
    box = r"\draw[%s] (%d,%d) rectangle ++(60,20);"
    name = r"\node[font=\scriptsize\bfseries\sffamily] at (%d,%d) {%s};"
    edge = r"\draw[->, >={Stealth[length=3.5pt]}, line width=0.5pt, draw=black!60] %s;"
    note = r"\node[font=\tiny\sffamily, text=black!70, anchor=%s] at (%d,%d) {%s};"
    out = [r"\begin{tikzpicture}[x=1pt, y=-1pt]",
           r"\draw[dashed, draw=black!60, line width=0.6pt] (0,0) rectangle ++(44,20);",
           r"\node[font=\scriptsize\sffamily, text=black!70] at (22,10) {created};"]
    for x, y, state, run in [(70, 0, "READY", False), (196, 0, "RUNNING", True),
                             (130, 56, "BLOCKED", False), (130, 96, "SLEEPING", False),
                             (256, 96, "ZOMBIE", False)]:
        style = ("draw=black, line width=0.8pt, fill=black!8" if run
                 else "draw=black!60, line width=0.6pt")
        out += [box % (style, x, y), name % (x + 30, y + 10, state)]
    for path in ["(44,10) -- (70,10)", "(130,6) -- (196,6)", "(196,14) -- (130,14)",
                 "(212,20) |- (190,66)", "(240,20) |- (190,106)",
                 "(256,10) -| (286,96)", "(130,66) -| (110,20)", "(130,106) -| (86,20)"]:
        out.append(edge % path)
    for anchor, x, y, text in [
            ("south", 163, 4, "picked by scheduler"),
            ("north", 163, 16, "slice ends or yield"),
            ("east", 210, 40, "waits on a lock"),
            ("west", 242, 40, r"\texttt{sys\_sleep()}"),
            ("west", 288, 40, "returns"),
            ("west", 112, 40, "woken"),
            ("east", 84, 40, "time is up"),
            ("north", 286, 118, "freed by the scheduler")]:
        out.append(note % (anchor, x, y, text))
    out.append(r"\end{tikzpicture}")
    return out


def fs_layout_tikz() -> list[str]:
    """The filesystem layout of section 12.2, redrawn from fs-layout.svg in
    TikZ.  Drawn in points at its final size (300 pt wide), so its text is
    the same size on every paper and fits the 6 x 9 page."""
    box = r"\draw[%s] (%d,0) rectangle (%d,26);"
    meta_style = "draw=black, line width=0.8pt, fill=black!8"
    data_style = "draw=black!60, line width=0.6pt"
    two = (r"\node[font=\scriptsize\sffamily, align=center] at (%g,13)"
           r" {\textbf{%s}\\[-1pt]%s};")
    one = r"\node[font=\scriptsize\sffamily] at (%g,13) {%s};"
    note = (r"\node[font=\tiny\sffamily, text=black!70, anchor=%s, align=center]"
            r" at (%g,%d) {%s};")
    out = [r"\begin{tikzpicture}[x=1pt, y=-1pt]"]
    for x0, x1, name, copy in [(0, 42, "directory", "copy A"), (158, 200, "directory", "copy B"),
                               (200, 234, "table", "copy A"), (234, 268, "table", "copy B")]:
        out += [box % (meta_style, x0, x1), two % ((x0 + x1) / 2, name, copy)]
    for x0, x1, name in [(42, 90, "cluster 0"), (110, 158, r"cluster $n{-}1$")]:
        out += [box % (data_style, x0, x1), one % ((x0 + x1) / 2, name)]
    out += [r"\draw[dashed, draw=black!60, line width=0.6pt]"
            r" (90,0) -- (110,0) (90,26) -- (110,26);",
            one % (100, r"\dots"),
            r"\draw[dashed, draw=black!60, line width=0.6pt] (268,0) rectangle (300,26);",
            note % ("center", 284, 13, r"BTstack\\12 KB"),
            r"\draw[draw=black!60, line width=0.5pt] (42,31) |- (158,35) -- (158,31);",
            r"\draw[draw=black!60, line width=0.5pt] (158,31) |- (268,35) -- (268,31);",
            note % ("south west", 0, -2, "1 MB into flash"),
            note % ("south east", 300, -2, "end of flash"),
            note % ("north", 21, 30, "sector 0"),
            note % ("north", 100, 38, r"file data: clusters of 4 KB\\(8 KB on the Plus 2 W)"),
            note % ("north", 213, 38, r"spare copy written\\on every commit"),
            r"\end{tikzpicture}"]
    return out


# Each figure in the book has a hand-made TikZ version for the PDF.
FIGURES = {"thread-states.svg": thread_states_tikz, "fs-layout.svg": fs_layout_tikz}


def render_figure(line: str) -> list[str]:
    """Render an image line, with its alt text up to ":" as the caption."""
    m = re.match(r"!\[([^\]]*)\]\(([^)]+)\)", line)
    if not m:
        sys.exit(f"cannot read the figure {line!r}")
    alt, src = m.groups()
    if src not in FIGURES:
        sys.exit(f"no LaTeX version of figure {src}; add one to FIGURES")
    caption = alt.split(":")[0]
    return ([r"\begin{figure}[htbp]", r"\centering"] + FIGURES[src]()
            + [r"\caption{" + md_inline(caption) + "}", r"\end{figure}", ""])


# Each render_* below starts at line i of a section and returns the LaTeX of
# one block and the number of the line after it.

def render_code(lines: list[str], i: int, marks_for: Marks) -> tuple[list[str], int]:
    """Render a fenced code block, with its index entries just before it."""
    end = i + 1
    while not lines[end].startswith("```"):
        end += 1
    pre = "".join(marks_for(k) for k in range(i, end + 1))
    out = [pre + "%"] if pre else []
    out += [r"\begin{Verbatim}"] + lines[i + 1:end] + [r"\end{Verbatim}", ""]
    return out, end + 1


def render_list(lines: list[str], i: int, marks_for: Marks) -> tuple[list[str], int]:
    """Render a bullet or numbered list and the lists nested in it."""
    out: list[str] = []
    stack: list[tuple[int, str]] = []       # the open lists: indent, environment
    while i < len(lines):
        m = ITEM_RX.match(lines[i])
        if not m:
            break
        indent = len(m.group(1))
        kind = "itemize" if m.group(2) in "-*" else "enumerate"
        while stack and indent < stack[-1][0]:
            out.append(r"\end{%s}" % stack.pop()[1])
        if stack and indent == stack[-1][0] and kind != stack[-1][1]:
            out.append(r"\end{%s}" % stack.pop()[1])
        if not stack or indent > stack[-1][0]:
            opt = "[label=\\arabic*.]" if kind == "enumerate" else ""
            out.append(r"\begin{%s}%s" % (kind, opt))
            stack.append((indent, kind))
        out.append(r"\item " + marks_for(i) + md_inline(m.group(3)))
        i += 1
    while stack:
        out.append(r"\end{%s}" % stack.pop()[1])
    return out + [""], i


def render_paragraph(lines: list[str], i: int, marks_for: Marks) -> tuple[list[str], int]:
    """Render the lines up to the next blank line or other block."""
    para = []
    while (i < len(lines) and lines[i].strip() and not lines[i].startswith(("```", "|", "!["))
           and not ITEM_RX.match(lines[i])):
        para.append(marks_for(i) + md_inline(lines[i].strip()))
        i += 1
    text = " ".join(para)
    return [r"\leavevmode" + text if text.startswith(r"\index") else text, ""], i


def render_body(lines: list[str], marks_for: Marks) -> list[str]:
    """Render the lines of one section. marks_for(n) returns \\index cmds."""
    out: list[str] = []
    i = 0
    while i < len(lines):
        line = lines[i]
        block: list[str] = []
        if not line.strip():
            i += 1
        elif line.startswith("```"):
            block, i = render_code(lines, i, marks_for)
        elif line.startswith("|"):
            rows = []
            while i < len(lines) and lines[i].startswith("|"):
                rows.append((i, split_row(lines[i])))
                i += 1
            block = render_table(rows, marks_for)
        elif line.startswith("!["):
            block = render_figure(line)
            i += 1
        elif ITEM_RX.match(line):
            block, i = render_list(lines, i, marks_for)
        else:
            block, i = render_paragraph(lines, i, marks_for)
        out += block
    return out


# ---------------------------------------------------------------------------
# Document
# ---------------------------------------------------------------------------

PREAMBLE = r"""\documentclass[%(fontsize)s, twoside, openright]{book}
\usepackage[%(geometry)s]{geometry}
%(marks)s
\usepackage{fontspec}
\setmainfont{TeX Gyre Pagella}
\setsansfont{TeX Gyre Heros}
\setmonofont{DejaVu Sans Mono}[Scale=0.82]
\usepackage{amssymb}
\usepackage{newunicodechar}
\newunicodechar{π}{\ensuremath{\pi}}
\newunicodechar{→}{\ensuremath{\rightarrow}}
\newunicodechar{⇄}{\ensuremath{\rightleftarrows}}
\usepackage{microtype}
\usepackage[dvipsnames]{xcolor}
\usepackage{booktabs, xltabular, array}
\newcolumntype{Y}{>{\raggedright\arraybackslash}X}
\setlength{\tabcolsep}{5pt}
\renewcommand{\arraystretch}{1.15}
\usepackage{enumitem}
\setlist{itemsep=2pt, topsep=4pt}
\usepackage{fvextra}
\fvset{fontsize=\small, breaklines=true, frame=leftline, framerule=0.8pt,
       rulecolor=\color{black!35}, xleftmargin=6pt, framesep=6pt}
\usepackage{tikz}
\usetikzlibrary{arrows.meta}
\usepackage[font=small, labelfont=bf]{caption}
\usepackage{titlesec}
\titleformat{\chapter}[display]{\normalfont\sffamily\bfseries\raggedright}
  {\large\MakeUppercase{\chaptertitlename}\ \thechapter}{8pt}{\Huge}
\titlespacing*{\chapter}{0pt}{30pt}{28pt}
\titleformat{\section}{\normalfont\sffamily\Large\bfseries}{\thesection}{0.8em}{}
\usepackage{fancyhdr}
\pagestyle{fancy}
\fancyhf{}
\fancyhead[LE]{\small\thepage\quad\nouppercase{\leftmark}}
\fancyhead[RO]{\small\nouppercase{\rightmark}\quad\thepage}
\renewcommand{\headrulewidth}{0.4pt}
\renewcommand{\chaptermark}[1]{\markboth{\ifnum\value{chapter}>0
  \ifnum\value{secnumdepth}>-1 \thechapter.\ \fi\fi #1}{}}
\renewcommand{\sectionmark}[1]{\markright{\thesection\ #1}}
\fancypagestyle{plain}{\fancyhf{}\fancyfoot[C]{\small\thepage}
  \renewcommand{\headrulewidth}{0pt}}
\usepackage{emptypage}
\newcommand{\code}[1]{\texttt{#1}}
\setlength{\emergencystretch}{2.5em}
\usepackage[noautomatic]{imakeidx}
\makeindex[intoc, columns=2, options=-s picoos.ist]
\usepackage[hidelinks, bookmarksnumbered]{hyperref}
\hypersetup{pdftitle={%(title)s}, pdfauthor={%(author)s}}
\setcounter{tocdepth}{1}
"""

INDEX_STYLE = r'''headings_flag 1
heading_prefix "\n\\indexspace\n\\textbf{\\sffamily "
heading_suffix "}\\nopagebreak\n"
delim_0 ", "
delim_1 ", "
'''


def title_page(title: str, author: str, version: str, when: str) -> list[str]:
    """The title page and the edition notice behind it."""
    return [
        r"\begin{titlepage}", r"\centering", r"\vspace*{0.25\textheight}",
        r"{\sffamily\bfseries\Huge " + tex_escape(title) + r"\par}",
        r"\vspace{1.5em}",
        r"{\Large An introduction to operating systems on the Raspberry Pi Pico\par}",
        r"\vfill", r"{\Large " + tex_escape(author) + r"\par}", r"\vspace{0.5em}",
        r"{\large Describes picoOS " + tex_escape(version) + r"\par}",
        r"\vspace{0.25\textheight}", r"\end{titlepage}",
        r"\thispagestyle{empty}", r"\vspace*{\fill}", r"\noindent",
        r"\textit{" + tex_escape(title) + r"}\\[2pt]",
        tex_escape(author) + r"\\[2pt]",
        r"Edition for picoOS " + tex_escape(version) + ", typeset " + when + r".",
        r"\cleardoublepage", "",
    ]


def section_heading(s: toc.Section) -> list[str]:
    """The heading of a section, or of the chapter that it opens."""
    if "." in s.sid:
        if s.chap != "P":
            return [heading("section", s.title)]
        title = md_inline(s.title)
        return [r"\section*{" + title + "}", r"\phantomsection",
                r"\addcontentsline{toc}{section}{" + title + "}"]
    if s.chap == "P":
        return [r"\chapter{Preface}", r"\markboth{Preface}{Preface}"]
    before = {"A": [r"\appendix"], "1": [r"\mainmatter"]}.get(s.chap, [])
    return before + [heading("chapter", s.title.split("—", 1)[-1].strip())]


def convert(md: str) -> tuple[str, str, list[str]]:
    """Returns the book's title, its author, and the lines of the document."""
    lines = md.rstrip("\n").split("\n")
    title = lines[0].lstrip("# ").strip()
    byline = lines[2] if len(lines) > 2 else ""
    author = byline.split(" · ")[0].strip()
    ver_m = re.search(r"describes picoOS (v[\d.]+\d)", md)
    check_version(ver_m.group(1) if ver_m else "")

    _, sections, _ = toc.number_sections(lines)
    plan = plan_index(sections)

    out = [r"\begin{document}", r"\frontmatter"]
    out += title_page(title, author, ver_m.group(1) if ver_m else "",
                      datetime.date.today().strftime("%B %Y"))
    out += [r"\tableofcontents", ""]

    for s in sections:
        def marks_for(n: int, marks: dict[int, list[str]] = plan.get(s.sid, {})) -> str:
            return "".join(index_cmd(t) for t in marks.get(n, []))

        out += section_heading(s)
        if marks_for(START):
            out.append(marks_for(START) + "%")
        out += render_body(s.body, marks_for)

    out += [r"\backmatter", r"\printindex", r"\end{document}"]
    return title, author, out


def check_version(book_ver: str) -> None:
    """Warn if the book's 'describes picoOS vX.Y.Z' differs from src/CMakeLists.txt."""
    if not CMAKE.exists():
        return
    cm = CMAKE.read_text(encoding="utf-8")
    parts = [re.search(rf"set\(PICOOS_VERSION_{k}\s+(\d+)\)", cm)
             for k in ("MAJOR", "MINOR", "EDIT")]
    if not all(parts):
        return
    src_ver = "v" + ".".join(m.group(1) for m in parts if m)
    if book_ver != src_ver:
        print(f"warning: the book says it describes picoOS {book_ver or '(no version)'}, "
              f"but src/CMakeLists.txt is {src_ver}; update the edition line in the preface")


def run_tool(*cmd: str) -> None:
    """Run a LaTeX tool in OUT_DIR; exit with the end of its log if it fails."""
    r = subprocess.run(cmd, cwd=OUT_DIR, capture_output=True, text=True, check=False)
    if r.returncode != 0:
        log = OUT_DIR / f"{STEM}.log"
        text = log.read_text(encoding="utf-8", errors="replace") if log.exists() else r.stdout
        sys.exit(f"{cmd[0]} failed:\n{text[-3000:]}")


def compile_pdf(pdf: Path) -> None:
    """Typeset the .tex file in OUT_DIR and copy the result to pdf."""
    for tool in ("lualatex", "makeindex"):
        if not shutil.which(tool):
            sys.exit(f"{tool} not found; install TeX Live (see docs/book/README.md)")

    latex = ("lualatex", "-interaction=nonstopmode", "-halt-on-error", f"{STEM}.tex")
    makeindex = ("makeindex", "-q", "-s", "picoos.ist", f"{STEM}.idx")
    run_tool(*latex)                              # 1: write .toc and .idx
    run_tool(*makeindex)
    run_tool(*latex)                              # 2: contents and index in place
    run_tool(*makeindex)
    run_tool(*latex)                              # 3: page numbers settle

    shutil.copyfile(OUT_DIR / f"{STEM}.pdf", pdf)
    log = (OUT_DIR / f"{STEM}.log").read_text(encoding="utf-8", errors="replace")
    missing = sorted(set(re.findall(r"Missing character: There is no (\S+)", log)))
    pages = re.search(r"Output written on .*?\((\d+) pages", log)
    print(f"wrote {pdf.relative_to(HERE.parent.parent)}"
          + (f" ({pages.group(1)} pages)" if pages else ""))
    if missing:
        print("warning: glyphs missing from the fonts:", " ".join(missing))


def main() -> None:
    """Write the .tex file and, unless --tex-only, typeset it."""
    ap = argparse.ArgumentParser(description="Typeset the picoOS book as a PDF.")
    ap.add_argument("--paper", choices=PAPERS, default="letter")
    ap.add_argument("--tex-only", action="store_true",
                    help="write the .tex file but do not compile it")
    args = ap.parse_args()

    md = toc.strip_generated(toc.BOOK.read_text(encoding="utf-8"))
    title, author, body = convert(md)
    pre = PREAMBLE % {"fontsize": BASE_FONT[args.paper], "geometry": PAPERS[args.paper],
                      "marks": MARKS.get(args.paper, ""),
                      "title": tex_escape(title), "author": tex_escape(author)}

    OUT_DIR.mkdir(exist_ok=True)
    tex = OUT_DIR / f"{STEM}.tex"
    tex.write_text(pre + "\n" + "\n".join(body) + "\n", encoding="utf-8")
    (OUT_DIR / "picoos.ist").write_text(INDEX_STYLE, encoding="utf-8")
    print(f"wrote {tex.relative_to(HERE.parent.parent)}")
    if not args.tex_only:
        suffix = "" if args.paper == "letter" else f"-{args.paper}"
        compile_pdf(HERE / f"{STEM}{suffix}.pdf")


if __name__ == "__main__":
    main()
