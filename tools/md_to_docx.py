#!/usr/bin/env python3
"""md_to_docx.py -- rebuild build/lx/linux_guest_report.docx from its markdown.

Why this exists: the report docx was edited in place for a dozen rounds, and the
chapter-15 insertion left its subsections out of order with the tail truncated.
The markdown is the single source of truth, so regenerate the docx from it:

    python tools/md_to_docx.py build/lx/linux_guest_report.md \
                               build/lx/linux_guest_report.docx

Supports the subset the report actually uses: ATX headings, fenced code blocks,
pipe tables, bullet/numbered lists, blockquotes, bold, inline code, and `---`.
Each top-level heading (except the first) starts a new page.  A real TOC field
is emitted with w:dirty="1" so Word refreshes page numbers on open.
"""
import re
import sys

from docx import Document
from docx.enum.section import WD_SECTION
from docx.enum.table import WD_TABLE_ALIGNMENT
from docx.enum.text import WD_ALIGN_PARAGRAPH, WD_BREAK
from docx.oxml import OxmlElement
from docx.oxml.ns import qn
from docx.shared import Cm, Pt, RGBColor

CJK = "微软雅黑"
BODY = "宋体"
MONO = "Consolas"


def set_cjk(run_or_style, face):
    """python-docx has no API for w:eastAsia; set it on the rPr directly."""
    rPr = run_or_style.element.get_or_add_rPr()
    rFonts = rPr.find(qn("w:rFonts"))
    if rFonts is None:
        rFonts = OxmlElement("w:rFonts")
        rPr.append(rFonts)
    rFonts.set(qn("w:eastAsia"), face)
    rFonts.set(qn("w:ascii"), face if face == MONO else rFonts.get(qn("w:ascii"), face))
    rFonts.set(qn("w:hAnsi"), rFonts.get(qn("w:hAnsi"), face))


def shade(el, hex_fill):
    shd = OxmlElement("w:shd")
    shd.set(qn("w:val"), "clear")
    shd.set(qn("w:color"), "auto")
    shd.set(qn("w:fill"), hex_fill)
    el.append(shd)


def add_field(paragraph, instr, dirty=True):
    """Insert a complex field (TOC / PAGE) with an optional dirty flag."""
    r = paragraph.add_run()
    fld_begin = OxmlElement("w:fldChar")
    fld_begin.set(qn("w:fldCharType"), "begin")
    if dirty:
        fld_begin.set(qn("w:dirty"), "true")
    r._r.append(fld_begin)

    r2 = paragraph.add_run()
    instr_el = OxmlElement("w:instrText")
    instr_el.set(qn("xml:space"), "preserve")
    instr_el.text = instr
    r2._r.append(instr_el)

    r3 = paragraph.add_run()
    sep = OxmlElement("w:fldChar")
    sep.set(qn("w:fldCharType"), "separate")
    r3._r.append(sep)

    r4 = paragraph.add_run("（右键「更新域」生成目录）")
    r4.font.size = Pt(9)
    r4.font.color.rgb = RGBColor(0x80, 0x80, 0x80)

    r5 = paragraph.add_run()
    end = OxmlElement("w:fldChar")
    end.set(qn("w:fldCharType"), "end")
    r5._r.append(end)


def style_document(doc):
    st = doc.styles

    normal = st["Normal"]
    normal.font.name = BODY
    normal.font.size = Pt(10.5)
    normal.paragraph_format.space_after = Pt(6)
    normal.paragraph_format.line_spacing = 1.35
    set_cjk(normal, BODY)

    specs = {
        "Title": (22, True, "000000"),
        "Heading 1": (18, True, "1A1A1A"),
        "Heading 2": (14, True, "1A1A1A"),
        "Heading 3": (12, True, "2E2E2E"),
        "Heading 4": (11, True, "2E2E2E"),
    }
    for name, (size, bold, color) in specs.items():
        s = st[name]
        s.font.name = CJK
        s.font.size = Pt(size)
        s.font.bold = bold
        s.font.color.rgb = RGBColor.from_string(color)
        s.paragraph_format.space_before = Pt(14 if name == "Heading 1" else 10)
        s.paragraph_format.space_after = Pt(8 if name == "Heading 1" else 4)
        s.paragraph_format.keep_with_next = True
        set_cjk(s, CJK)

    sec = doc.sections[0]
    sec.page_width = Cm(21.0)
    sec.page_height = Cm(29.7)
    sec.left_margin = Cm(2.4)
    sec.right_margin = Cm(2.4)
    sec.top_margin = Cm(2.4)
    sec.bottom_margin = Cm(2.2)

    footer = sec.footer.paragraphs[0]
    footer.alignment = WD_ALIGN_PARAGRAPH.CENTER
    add_field(footer, "PAGE", dirty=False)


INLINE = re.compile(r"(\*\*.+?\*\*|`[^`]+`)")


def add_inline(par, text, size=None, mono=False):
    for chunk in INLINE.split(text):
        if not chunk:
            continue
        if chunk.startswith("**") and chunk.endswith("**") and len(chunk) > 4:
            r = par.add_run(chunk[2:-2])
            r.bold = True
        elif chunk.startswith("`") and chunk.endswith("`") and len(chunk) > 2:
            r = par.add_run(chunk[1:-1])
            r.font.name = MONO
            r.font.size = Pt((size or 10.5) - 1.0)
            set_cjk(r, MONO)
        else:
            r = par.add_run(chunk)
        if size:
            r.font.size = Pt(size)
        if mono:
            r.font.name = MONO


def add_code_block(doc, lines):
    p = doc.add_paragraph()
    pf = p.paragraph_format
    pf.space_before = Pt(4)
    pf.space_after = Pt(8)
    pf.line_spacing = 1.0
    pf.left_indent = Cm(0.3)
    shade(p._p.get_or_add_pPr(), "F4F5F7")
    for i, line in enumerate(lines):
        r = p.add_run(line)
        r.font.name = MONO
        r.font.size = Pt(8.5)
        set_cjk(r, MONO)
        if i != len(lines) - 1:
            r.add_break(WD_BREAK.LINE)


def add_table(doc, rows):
    header, body = rows[0], rows[1:]
    ncol = len(header)
    t = doc.add_table(rows=len(rows), cols=ncol)
    t.style = "Table Grid"
    t.alignment = WD_TABLE_ALIGNMENT.CENTER
    t.autofit = True
    for r_i, row in enumerate([header] + body):
        for c_i in range(ncol):
            cell = t.cell(r_i, c_i)
            cell.text = ""
            par = cell.paragraphs[0]
            par.paragraph_format.space_after = Pt(2)
            par.paragraph_format.line_spacing = 1.15
            text = row[c_i] if c_i < len(row) else ""
            add_inline(par, text, size=9.0)
            if r_i == 0:
                for run in par.runs:
                    run.bold = True
                shade(cell._tc.get_or_add_tcPr(), "EDEFF2")
    doc.add_paragraph().paragraph_format.space_after = Pt(2)


def split_row(line):
    cells = [c.strip() for c in line.strip().strip("|").split("|")]
    return cells


def build(md_path, docx_path):
    raw = open(md_path, encoding="utf-8").read().splitlines()
    doc = Document()
    style_document(doc)

    i = 0
    first_h1 = True
    pending_toc = False
    while i < len(raw):
        line = raw[i]
        stripped = line.strip()

        # ---- blank ----
        if not stripped:
            i += 1
            continue

        # ---- cover front matter, then the TOC field ----
        if pending_toc:
            if stripped == "---":
                toc = doc.add_paragraph()
                add_field(toc, r'TOC \o "1-3" \h \z \u')
                doc.add_page_break()
                pending_toc = False
            else:
                p = doc.add_paragraph()
                p.alignment = WD_ALIGN_PARAGRAPH.CENTER
                add_inline(p, stripped, size=10.0)
            i += 1
            continue

        # ---- horizontal rule ----
        if set(stripped) <= {"-"} and len(stripped) >= 3:
            i += 1
            continue

        # ---- fenced code ----
        if stripped.startswith("```"):
            i += 1
            buf = []
            while i < len(raw) and not raw[i].strip().startswith("```"):
                buf.append(raw[i].rstrip())
                i += 1
            i += 1
            add_code_block(doc, buf)
            continue

        # ---- table ----
        if stripped.startswith("|") and i + 1 < len(raw) and re.match(
            r"^\|[\s:\-|]+\|$", raw[i + 1].strip()
        ):
            rows = [split_row(stripped)]
            i += 2
            while i < len(raw) and raw[i].strip().startswith("|"):
                rows.append(split_row(raw[i]))
                i += 1
            add_table(doc, rows)
            continue

        # ---- headings ----
        m = re.match(r"^(#{1,6})\s+(.*)$", stripped)
        if m:
            level = len(m.group(1))
            text = m.group(2).strip()
            # The markdown is not consistent about chapter depth ("#" for most
            # stages, "##" for 14/15), so pin every "第 N 阶段" to Heading 1.
            if re.match(r"^第\s*\d+\s*阶段", text):
                level = 1
            if level == 1:
                if first_h1:
                    p = doc.add_paragraph(style="Title")
                    add_inline(p, text)
                    p.alignment = WD_ALIGN_PARAGRAPH.CENTER
                    first_h1 = False
                    pending_toc = True
                else:
                    doc.add_page_break()
                    doc.add_heading(text, level=1)
            else:
                doc.add_heading(text, level=min(level, 4))
            i += 1
            continue

        # ---- lists ----
        m = re.match(r"^[-*]\s+(.*)$", stripped)
        if m:
            p = doc.add_paragraph(style="List Bullet")
            add_inline(p, m.group(1))
            i += 1
            continue
        m = re.match(r"^\d+[.)]\s+(.*)$", stripped)
        if m:
            p = doc.add_paragraph(style="List Number")
            add_inline(p, m.group(1))
            i += 1
            continue

        # ---- blockquote ----
        if stripped.startswith(">"):
            p = doc.add_paragraph()
            p.paragraph_format.left_indent = Cm(0.6)
            add_inline(p, stripped.lstrip("> ").strip())
            for r in p.runs:
                r.italic = True
            i += 1
            continue

        # ---- body paragraph ----
        p = doc.add_paragraph()
        add_inline(p, stripped)
        i += 1

    doc.save(docx_path)
    print("wrote", docx_path)


if __name__ == "__main__":
    build(sys.argv[1], sys.argv[2])
