#!/usr/bin/env python3
"""Generate a thesis-grade, strictly black-and-white, 100% Arial DOCX report
from docs/BAO_CAO_TIEN_DO_M4.md with auto-verified page numbers in TOC/lists.
"""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import List, Optional, Tuple

try:
    from PIL import Image
except ImportError:
    Image = None

# Allow pure-Python python-docx installed under python3.12 user site-packages
_py312_site = "/home/hung/.local/lib/python3.12/site-packages"
if os.path.isdir(_py312_site) and _py312_site not in sys.path:
    sys.path.append(_py312_site)

import docx
from docx import Document
from docx.enum.section import WD_SECTION
from docx.enum.table import WD_ALIGN_VERTICAL, WD_TABLE_ALIGNMENT
from docx.enum.text import WD_ALIGN_PARAGRAPH, WD_TAB_ALIGNMENT, WD_TAB_LEADER
from docx.oxml import OxmlElement, parse_xml
from docx.oxml.ns import nsdecls, qn
from docx.shared import Cm, Pt, RGBColor

ROOT = Path("/home/hung/UIT/DO_AN_1")
MD_PATH = ROOT / "docs" / "BAO_CAO_TIEN_DO_M4.md"
DOCS_DIR = ROOT / "docs"
OUT_DOCX = ROOT / "BaoCao" / "Bao_cao_Tien_do_M4_N06.docx"

BLACK = RGBColor(0x00, 0x00, 0x00)
HEADER_SHADE = "EAEAEA"
NOTE_SHADE = "F5F5F5"


def force_run_arial(run, size_pt: float, bold: bool = False, italic: bool = False):
    run.font.name = "Arial"
    run.font.size = Pt(size_pt)
    run.font.bold = bold
    run.font.italic = italic
    run.font.color.rgb = BLACK
    rPr = run._r.get_or_add_rPr()
    rFonts = rPr.find(qn("w:rFonts"))
    if rFonts is None:
        rFonts = OxmlElement("w:rFonts")
        rPr.insert(0, rFonts)
    for attr in ("ascii", "hAnsi", "cs", "eastAsia"):
        rFonts.set(qn(f"w:{attr}"), "Arial")


def force_style_arial(style, size_pt: float, bold: bool = False, italic: bool = False):
    style.font.name = "Arial"
    style.font.size = Pt(size_pt)
    style.font.bold = bold
    style.font.italic = italic
    style.font.color.rgb = BLACK
    rPr = style.element.get_or_add_rPr()
    rFonts = rPr.find(qn("w:rFonts"))
    if rFonts is None:
        rFonts = OxmlElement("w:rFonts")
        rPr.insert(0, rFonts)
    for attr in ("ascii", "hAnsi", "cs", "eastAsia"):
        rFonts.set(qn(f"w:{attr}"), "Arial")


def set_para_bottom_border(para, sz: str = "6", space: str = "4"):
    pPr = para._p.get_or_add_pPr()
    pBdr = OxmlElement("w:pBdr")
    bottom = OxmlElement("w:bottom")
    bottom.set(qn("w:val"), "single")
    bottom.set(qn("w:sz"), sz)
    bottom.set(qn("w:space"), space)
    bottom.set(qn("w:color"), "000000")
    pBdr.append(bottom)
    pPr.append(pBdr)


def set_para_top_border(para, sz: str = "4", space: str = "4"):
    pPr = para._p.get_or_add_pPr()
    pBdr = OxmlElement("w:pBdr")
    top = OxmlElement("w:top")
    top.set(qn("w:val"), "single")
    top.set(qn("w:sz"), sz)
    top.set(qn("w:space"), space)
    top.set(qn("w:color"), "000000")
    pBdr.append(top)
    pPr.append(pBdr)


def set_callout_style(para):
    pPr = para._p.get_or_add_pPr()
    shd = parse_xml(f'<w:shd {nsdecls("w")} w:fill="{NOTE_SHADE}"/>')
    pPr.append(shd)
    pBdr = parse_xml(
        f'<w:pBdr {nsdecls("w")}>'
        f'  <w:left w:val="single" w:sz="18" w:space="8" w:color="000000"/>'
        f'  <w:top w:val="single" w:sz="4" w:space="4" w:color="000000"/>'
        f'  <w:bottom w:val="single" w:sz="4" w:space="4" w:color="000000"/>'
        f'  <w:right w:val="single" w:sz="4" w:space="8" w:color="000000"/>'
        f'</w:pBdr>'
    )
    pPr.append(pBdr)


def set_cell_shading(cell, fill_hex: str):
    tcPr = cell._tc.get_or_add_tcPr()
    shd = parse_xml(f'<w:shd {nsdecls("w")} w:fill="{fill_hex}"/>')
    tcPr.append(shd)


def set_cell_margins(cell, top=80, bottom=80, left=110, right=110):
    tcPr = cell._tc.get_or_add_tcPr()
    tcMar = OxmlElement("w:tcMar")
    for side, val in (("top", top), ("bottom", bottom), ("left", left), ("right", right)):
        el = OxmlElement(f"w:{side}")
        el.set(qn("w:w"), str(val))
        el.set(qn("w:type"), "dxa")
        tcMar.append(el)
    tcPr.append(tcMar)


def set_table_borders_bw(table, outer_sz="8", inner_sz="4"):
    tblPr = table._tbl.tblPr
    borders = parse_xml(
        f'<w:tblBorders {nsdecls("w")}>'
        f'  <w:top w:val="single" w:sz="{outer_sz}" w:space="0" w:color="000000"/>'
        f'  <w:bottom w:val="single" w:sz="{outer_sz}" w:space="0" w:color="000000"/>'
        f'  <w:left w:val="single" w:sz="{outer_sz}" w:space="0" w:color="000000"/>'
        f'  <w:right w:val="single" w:sz="{outer_sz}" w:space="0" w:color="000000"/>'
        f'  <w:insideH w:val="single" w:sz="{inner_sz}" w:space="0" w:color="000000"/>'
        f'  <w:insideV w:val="single" w:sz="{inner_sz}" w:space="0" w:color="000000"/>'
        f'</w:tblBorders>'
    )
    tblPr.append(borders)


def set_table_no_borders(table):
    tblPr = table._tbl.tblPr
    borders = parse_xml(
        f'<w:tblBorders {nsdecls("w")}>'
        f'  <w:top w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'  <w:bottom w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'  <w:left w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'  <w:right w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'  <w:insideH w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'  <w:insideV w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'</w:tblBorders>'
    )
    tblPr.append(borders)


def set_row_cant_split(row):
    trPr = row._tr.get_or_add_trPr()
    trPr.append(OxmlElement("w:cantSplit"))


def set_row_header(row):
    trPr = row._tr.get_or_add_trPr()
    trPr.append(OxmlElement("w:tblHeader"))


def add_field(para, field_text: str, size_pt: float = 9.5, italic: bool = False):
    def _add_r(el):
        r = para.add_run()
        force_run_arial(r, size_pt=size_pt, italic=italic)
        r._r.append(el)

    fld1 = OxmlElement("w:fldChar")
    fld1.set(qn("w:fldCharType"), "begin")
    _add_r(fld1)

    instr = OxmlElement("w:instrText")
    instr.set(qn("xml:space"), "preserve")
    instr.text = f" {field_text} "
    _add_r(instr)

    fld2 = OxmlElement("w:fldChar")
    fld2.set(qn("w:fldCharType"), "separate")
    _add_r(fld2)

    r_placeholder = para.add_run("1")
    force_run_arial(r_placeholder, size_pt=size_pt, italic=italic)

    fld3 = OxmlElement("w:fldChar")
    fld3.set(qn("w:fldCharType"), "end")
    _add_r(fld3)


def clear_page_borders(section):
    sectPr = section._sectPr
    existing = sectPr.find(qn("w:pgBorders"))
    if existing is not None:
        sectPr.remove(existing)
    pgBorders = parse_xml(
        f'<w:pgBorders {nsdecls("w")} w:offsetFrom="page">'
        f'  <w:top w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'  <w:left w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'  <w:bottom w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'  <w:right w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
        f'</w:pgBorders>'
    )
    sectPr.append(pgBorders)


def clean_md_heading(text: str) -> str:
    return re.sub(r"`([^`]+)`", r"\1", text).strip()
def set_cover_page_border(section):
    sectPr = section._sectPr
    pgBorders = parse_xml(
        f'<w:pgBorders {nsdecls("w")} w:offsetFrom="page">'
        f'  <w:top w:val="double" w:sz="12" w:space="28" w:color="000000"/>'
        f'  <w:left w:val="double" w:sz="12" w:space="28" w:color="000000"/>'
        f'  <w:bottom w:val="double" w:sz="12" w:space="28" w:color="000000"/>'
        f'  <w:right w:val="double" w:sz="12" w:space="28" w:color="000000"/>'
        f'</w:pgBorders>'
    )
    sectPr.append(pgBorders)


def add_bookmark(para, bm_id: int, bm_name: str):
    start = OxmlElement("w:bookmarkStart")
    start.set(qn("w:id"), str(bm_id))
    start.set(qn("w:name"), bm_name)
    end = OxmlElement("w:bookmarkEnd")
    end.set(qn("w:id"), str(bm_id))
    p = para._p
    pPr = p.find(qn("w:pPr"))
    if pPr is not None:
        pPr.addnext(start)
    else:
        p.insert(0, start)
    p.append(end)


def add_internal_hyperlink_line(
    para,
    label: str,
    pg: str,
    anchor: str,
    size_pt: float,
    bold: bool = False,
):
    hl = OxmlElement("w:hyperlink")
    hl.set(qn("w:anchor"), anchor)
    hl.set(qn("w:history"), "1")

    def _make_run(txt: Optional[str] = None, add_tab: bool = False):
        r = OxmlElement("w:r")
        rPr = OxmlElement("w:rPr")
        rFonts = OxmlElement("w:rFonts")
        for attr in ("ascii", "hAnsi", "cs", "eastAsia"):
            rFonts.set(qn(f"w:{attr}"), "Arial")
        rPr.append(rFonts)
        if bold:
            rPr.append(OxmlElement("w:b"))
            rPr.append(OxmlElement("w:bCs"))
        color = OxmlElement("w:color")
        color.set(qn("w:val"), "000000")
        rPr.append(color)
        sz = OxmlElement("w:sz")
        sz.set(qn("w:val"), str(int(round(size_pt * 2))))
        rPr.append(sz)
        szCs = OxmlElement("w:szCs")
        szCs.set(qn("w:val"), str(int(round(size_pt * 2))))
        rPr.append(szCs)
        u = OxmlElement("w:u")
        u.set(qn("w:val"), "none")
        rPr.append(u)
        r.append(rPr)
        if add_tab:
            r.append(OxmlElement("w:tab"))
        if txt is not None:
            t = OxmlElement("w:t")
            t.set(qn("xml:space"), "preserve")
            t.text = txt
            r.append(t)
        return r

    hl.append(_make_run(txt=label))
    hl.append(_make_run(txt=pg, add_tab=True))
    para._p.append(hl)


def set_page_number_format(section, fmt: str = "decimal", start: Optional[int] = None):
    sectPr = section._sectPr
    pgNumType = sectPr.find(qn("w:pgNumType"))
    if pgNumType is None:
        pgNumType = OxmlElement("w:pgNumType")
        sectPr.append(pgNumType)
    pgNumType.set(qn("w:fmt"), fmt)
    if start is not None:
        pgNumType.set(qn("w:start"), str(start))


def add_external_hyperlink(
    para,
    url: str,
    display_text: str,
    size_pt: float,
    bold: bool = False,
):
    part = para.part
    r_id = part.relate_to(
        url, docx.opc.constants.RELATIONSHIP_TYPE.HYPERLINK, is_external=True
    )
    hl = OxmlElement("w:hyperlink")
    hl.set(qn("r:id"), r_id)
    r = OxmlElement("w:r")
    rPr = OxmlElement("w:rPr")
    rFonts = OxmlElement("w:rFonts")
    for attr in ("ascii", "hAnsi", "cs", "eastAsia"):
        rFonts.set(qn(f"w:{attr}"), "Arial")
    rPr.append(rFonts)
    if bold:
        rPr.append(OxmlElement("w:b"))
        rPr.append(OxmlElement("w:bCs"))
    color = OxmlElement("w:color")
    color.set(qn("w:val"), "000000")
    rPr.append(color)
    sz = OxmlElement("w:sz")
    sz.set(qn("w:val"), str(int(round(size_pt * 2))))
    rPr.append(sz)
    szCs = OxmlElement("w:szCs")
    szCs.set(qn("w:val"), str(int(round(size_pt * 2))))
    rPr.append(szCs)
    u = OxmlElement("w:u")
    u.set(qn("w:val"), "single")
    rPr.append(u)
    r.append(rPr)
    t = OxmlElement("w:t")
    t.set(qn("xml:space"), "preserve")
    t.text = display_text
    r.append(t)
    hl.append(r)
    para._p.append(hl)


def add_text_with_urls(
    para,
    text: str,
    size_pt: float,
    bold: bool = False,
    italic: bool = False,
):
    url_pat = re.compile(r"(https?://[^\s)\]>]+)")
    pos = 0
    for m in url_pat.finditer(text):
        if m.start() > pos:
            r = para.add_run(text[pos : m.start()])
            force_run_arial(r, size_pt, bold=bold, italic=italic)
        url = m.group(1)
        add_external_hyperlink(para, url, url, size_pt=size_pt, bold=bold)
        pos = m.end()
    if pos < len(text):
        r = para.add_run(text[pos:])
        force_run_arial(r, size_pt, bold=bold, italic=italic)


def add_inline_formatted(
    para,
    text: str,
    base_size: float = 11.5,
    base_bold: bool = False,
    base_italic: bool = False,
):
    """Parse markdown links, URLs, **bold**, *italic*, and `code` strictly in Arial #000000."""
    # Strip markdown links [label](file:///...) -> label
    text = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", text)
    # Tokenize **...**, `...`, *...*
    pattern = re.compile(r"(\*\*[^*]+\*\*|`[^`]+`|\*[^*]+\*)")
    pos = 0
    for m in pattern.finditer(text):
        if m.start() > pos:
            add_text_with_urls(
                para, text[pos : m.start()], base_size, bold=base_bold, italic=base_italic
            )
        tok = m.group(0)
        if tok.startswith("**") and tok.endswith("**"):
            inner = tok[2:-2]
            sub_pat = re.compile(r"(`[^`]+`)")
            spos = 0
            for sm in sub_pat.finditer(inner):
                if sm.start() > spos:
                    add_text_with_urls(
                        para, inner[spos : sm.start()], base_size, bold=True, italic=base_italic
                    )
                add_text_with_urls(
                    para, sm.group(0)[1:-1], base_size - 0.5, bold=True, italic=base_italic
                )
                spos = sm.end()
            if spos < len(inner):
                add_text_with_urls(
                    para, inner[spos:], base_size, bold=True, italic=base_italic
                )
        elif tok.startswith("`") and tok.endswith("`"):
            inner_code = tok[1:-1]
            is_url = inner_code.startswith("http://") or inner_code.startswith("https://")
            add_text_with_urls(
                para,
                inner_code,
                base_size if is_url else base_size - 0.5,
                bold=base_bold or (not is_url),
                italic=base_italic,
            )
        elif tok.startswith("*") and tok.endswith("*"):
            add_text_with_urls(
                para, tok[1:-1], base_size, bold=base_bold, italic=True
            )
        pos = m.end()
    if pos < len(text):
        add_text_with_urls(
            para, text[pos:], base_size, bold=base_bold, italic=base_italic
        )


def configure_header_footer(section, is_roman: bool = False, total_body_pages: int = 1):
    section.different_first_page_header_footer = False
    section.header.is_linked_to_previous = False
    section.footer.is_linked_to_previous = False

    # Clear default empty paragraphs and use 2-col borderless tables for exact flush-left/right alignment
    for container, is_hdr in ((section.header, True), (section.footer, False)):
        for p in list(container.paragraphs):
            p._element.getparent().remove(p._element)
        tbl = container.add_table(rows=1, cols=2, width=Cm(15.8))
        tbl.alignment = WD_TABLE_ALIGNMENT.CENTER
        tblPr = tbl._tbl.tblPr
        bdr_side = "bottom" if is_hdr else "top"
        tblPr.append(
            parse_xml(
                f'<w:tblBorders {nsdecls("w")}>'
                f'  <w:top w:val="{"single" if not is_hdr else "none"}" w:sz="4" w:space="0" w:color="000000"/>'
                f'  <w:bottom w:val="{"single" if is_hdr else "none"}" w:sz="4" w:space="0" w:color="000000"/>'
                f'  <w:left w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
                f'  <w:right w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
                f'  <w:insideH w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
                f'  <w:insideV w:val="none" w:sz="0" w:space="0" w:color="auto"/>'
                f'</w:tblBorders>'
            )
        )
        tbl.autofit = False
        c0, c1 = tbl.rows[0].cells[0], tbl.rows[0].cells[1]
        tbl.columns[0].width = Cm(11.2)
        tbl.columns[1].width = Cm(4.6)
        c0.width, c1.width = Cm(11.2), Cm(4.6)
        set_cell_margins(c0, top=40 if not is_hdr else 0, bottom=40 if is_hdr else 0, left=0, right=40)
        set_cell_margins(c1, top=40 if not is_hdr else 0, bottom=40 if is_hdr else 0, left=40, right=0)

        p0 = c0.paragraphs[0]
        p0.alignment = WD_ALIGN_PARAGRAPH.LEFT
        p0.paragraph_format.space_before = Pt(0)
        p0.paragraph_format.space_after = Pt(0)
        p1 = c1.paragraphs[0]
        p1.alignment = WD_ALIGN_PARAGRAPH.RIGHT
        p1.paragraph_format.space_before = Pt(0)
        p1.paragraph_format.space_after = Pt(0)

        if is_hdr:
            r0 = p0.add_run("Đồ án 1 (CE201) – Nhóm N06")
            force_run_arial(r0, 9.5, italic=True)
            r1 = p1.add_run("Báo cáo tiến độ Mốc M4")
            force_run_arial(r1, 9.5, italic=True)
        else:
            r0 = p0.add_run("Trường Đại học Công nghệ Thông tin – ĐHQG-HCM")
            force_run_arial(r0, 9.5)
            r1 = p1.add_run("Trang ")
            force_run_arial(r1, 9.5)
            add_field(p1, "PAGE", size_pt=9.5)
            if not is_roman:
                r2 = p1.add_run(f" / {total_body_pages}")
                force_run_arial(r2, 9.5)


@dataclass
class DocBlock:
    kind: str  # h1, h2, h3, para, bullet, num_item, quote, table, image
    text: str = ""
    rows: List[List[str]] = field(default_factory=list)
    alignments: List[str] = field(default_factory=list)
    img_path: Optional[Path] = None
    indent_level: int = 0


def parse_markdown_body(md_text: str) -> List[DocBlock]:
    lines = md_text.splitlines()
    blocks: List[DocBlock] = []
    i = 0
    # Skip top title metadata up to line after first '---'
    # Keep Thành viên table & Ghi chú minh bạch!
    while i < len(lines) and not lines[i].startswith("### THÀNH VIÊN"):
        i += 1

    while i < len(lines):
        line = lines[i]
        stripped = line.strip()

        if not stripped or stripped == "---":
            i += 1
            continue

        if stripped.startswith("## "):
            blocks.append(DocBlock(kind="h1", text=stripped[3:].strip()))
            i += 1
            continue

        if stripped.startswith("### "):
            blocks.append(DocBlock(kind="h2", text=stripped[4:].strip()))
            i += 1
            continue

        if stripped.startswith("> "):
            quote_lines = [stripped[2:].strip()]
            i += 1
            while i < len(lines) and lines[i].strip().startswith("> "):
                quote_lines.append(lines[i].strip()[2:].strip())
                i += 1
            blocks.append(DocBlock(kind="quote", text=" ".join(quote_lines)))
            continue

        if stripped.startswith("!["):
            m = re.match(r"^!\[([^\]]*)\]\(([^)]+)\)$", stripped)
            if m:
                caption = m.group(1).strip()
                rel_path = m.group(2).strip()
                blocks.append(
                    DocBlock(kind="image", text=caption, img_path=DOCS_DIR / rel_path)
                )
            i += 1
            continue

        if stripped.startswith("|") and i + 1 < len(lines) and "---" in lines[i + 1]:
            table_lines = []
            while i < len(lines) and lines[i].strip().startswith("|"):
                table_lines.append(lines[i].strip())
                i += 1
            header = [c.strip() for c in table_lines[0].strip("|").split("|")]
            sep = [c.strip() for c in table_lines[1].strip("|").split("|")]
            aligns = []
            for s in sep:
                if s.startswith(":") and s.endswith(":"):
                    aligns.append("center")
                elif s.endswith(":"):
                    aligns.append("right")
                else:
                    aligns.append("left")
            rows = [header]
            for tl in table_lines[2:]:
                cols = [c.strip() for c in tl.strip("|").split("|")]
                while len(cols) < len(header):
                    cols.append("")
                rows.append(cols[: len(header)])
            blocks.append(DocBlock(kind="table", rows=rows, alignments=aligns))
            continue

        m_bullet = re.match(r"^(\s*)[*-]\s+(.*)$", line)
        if m_bullet:
            lvl = 1 if len(m_bullet.group(1)) >= 2 else 0
            blocks.append(
                DocBlock(kind="bullet", text=m_bullet.group(2).strip(), indent_level=lvl)
            )
            i += 1
            continue

        m_num = re.match(r"^(\d+)\.\s+(.*)$", stripped)
        if m_num:
            blocks.append(DocBlock(kind="num_item", text=f"{m_num.group(1)}. {m_num.group(2).strip()}"))
            i += 1
            continue

        blocks.append(DocBlock(kind="para", text=stripped))
        i += 1

    return blocks


TABLE_TITLES = [
    "Phân công nhiệm vụ và kết quả thực hiện Mốc M4 của nhóm N06",
    "Tổng hợp các lỗi từ Mốc M3 đã khắc phục và nâng cấp trước khi đo Mốc M4",
    "Diễn biến số liệu thực tế trong thử nghiệm ngắt kết nối Cloud 30 phút",
    "Kết quả đo độ trễ, tỉ lệ bản tin và tài nguyên board MYIR (đợt thử nghiệm 13/12/2026)",
    "Tổng hợp chỉ số định lượng phiên vận hành dài hạn liên tục (ngày 14/12/2026)",
    "Diễn biến vận hành theo từng mốc giờ trích xuất từ tệp log m4_14dec_board.csv",
    "Tổng kết đánh giá mức độ đạt 5 tiêu chí bắt buộc của Mốc M4",
]


def add_cover_page(doc: Document):
    sec = doc.sections[0]
    sec.page_width = Cm(21.0)
    sec.page_height = Cm(29.7)
    sec.top_margin = Cm(2.4)
    sec.bottom_margin = Cm(2.2)
    sec.left_margin = Cm(2.5)
    sec.right_margin = Cm(2.5)
    set_cover_page_border(sec)

    def _cpara(text: str, size: float, bold: bool = False, italic: bool = False, before: float = 0, after: float = 4):
        p = doc.add_paragraph()
        p.alignment = WD_ALIGN_PARAGRAPH.CENTER
        p.paragraph_format.space_before = Pt(before)
        p.paragraph_format.space_after = Pt(after)
        p.paragraph_format.line_spacing = 1.25
        r = p.add_run(text)
        force_run_arial(r, size, bold=bold, italic=italic)
        return p

    _cpara("ĐẠI HỌC QUỐC GIA THÀNH PHỐ HỒ CHÍ MINH", 12.5, bold=True, before=0, after=2)
    _cpara("TRƯỜNG ĐẠI HỌC CÔNG NGHỆ THÔNG TIN", 13.5, bold=True, before=0, after=6)
    _cpara("────────────────────────", 12, bold=True, before=0, after=36)

    _cpara("BÁO CÁO TIẾN ĐỘ MỐC M4", 16, bold=True, before=6, after=6)
    _cpara("MÔN HỌC: ĐỒ ÁN 1 (CE201)", 13, bold=True, before=0, after=26)

    # Boxed title banner in pure black-and-white
    title_tbl = doc.add_table(rows=1, cols=1)
    title_tbl.alignment = WD_TABLE_ALIGNMENT.CENTER
    set_table_borders_bw(title_tbl, outer_sz="12", inner_sz="0")
    cell = title_tbl.cell(0, 0)
    cell.width = Cm(15.2)
    set_cell_margins(cell, top=180, bottom=180, left=180, right=180)
    set_cell_shading(cell, "F7F7F7")
    tp1 = cell.paragraphs[0]
    tp1.alignment = WD_ALIGN_PARAGRAPH.CENTER
    tp1.paragraph_format.space_before = Pt(4)
    tp1.paragraph_format.space_after = Pt(6)
    tp1.paragraph_format.line_spacing = 1.3
    rt1 = tp1.add_run(
        "ĐỀ TÀI:\nXÂY DỰNG MẠNG NODE THU THẬP DỮ LIỆU MÔI TRƯỜNG\n"
        "TRÊN NỀN TẢNG NHÚNG LINUX i.MX6 (MYIR) TRUYỀN VỀ NỀN TẢNG IoT"
    )
    force_run_arial(rt1, 14.5, bold=True)

    tp2 = cell.add_paragraph()
    tp2.alignment = WD_ALIGN_PARAGRAPH.CENTER
    tp2.paragraph_format.space_before = Pt(4)
    tp2.paragraph_format.space_after = Pt(4)
    rt2 = tp2.add_run(
        "Nội dung Mốc M4: Khắc phục lỗi M3, kiểm chứng Store-and-Forward 30 phút,\n"
        "đổi chu kỳ cấu hình động, đo độ trễ và vận hành dài hạn liên tục"
    )
    force_run_arial(rt2, 11, italic=True)

    _cpara("", 12, before=24, after=0)

    # Metadata table (borderless, aligned neatly)
    meta_tbl = doc.add_table(rows=4, cols=2)
    meta_tbl.alignment = WD_TABLE_ALIGNMENT.CENTER
    set_table_no_borders(meta_tbl)
    meta_rows = [
        ("Mã nhóm thực hiện:", "Nhóm N06 – Đồ án 1 (CE201)"),
        ("Sinh viên thực hiện:", "1. Mai Thế Hùng – MSSV: 24520598 (Trưởng nhóm, Gateway Linux)\n2. Phan Xuân Hoàng – MSSV: 24520566 (Firmware ESP32 & Cảm biến)"),
        ("Nền tảng phần cứng:", "MYIR MYS-6ULX-IND (NXP i.MX 6ULL ARM Cortex-A7) & 02 Node ESP32"),
        ("Mốc nghiệm thu:", "Mốc M4 (Tuần 11) – Ngày hoàn thành báo cáo: 14/12/2026"),
    ]
    col_w = [Cm(5.0), Cm(10.2)]
    for idx, (k, v) in enumerate(meta_rows):
        row = meta_tbl.rows[idx]
        set_row_cant_split(row)
        c0, c1 = row.cells[0], row.cells[1]
        c0.width, c1.width = col_w[0], col_w[1]
        set_cell_margins(c0, top=60, bottom=60, left=60, right=60)
        set_cell_margins(c1, top=60, bottom=60, left=60, right=60)
        p0 = c0.paragraphs[0]
        p0.paragraph_format.space_after = Pt(2)
        p0.paragraph_format.line_spacing = 1.25
        r0 = p0.add_run(k)
        force_run_arial(r0, 11.5, bold=True)
        p1 = c1.paragraphs[0]
        p1.paragraph_format.space_after = Pt(2)
        p1.paragraph_format.line_spacing = 1.25
        r1 = p1.add_run(v)
        force_run_arial(r1, 11.5, bold=False)

    _cpara("", 12, before=38, after=0)
    _cpara("THÀNH PHỐ HỒ CHÍ MINH, THÁNG 12 NĂM 2026", 12, bold=True, before=6, after=0)


def add_front_matter(
    doc: Document,
    toc_entries: List[Tuple[str, int, str]],
    table_entries: List[Tuple[str, str]],
    figure_entries: List[Tuple[str, str]],
    first_section: bool = False,
):
    sec = doc.sections[0] if first_section else doc.add_section(WD_SECTION.NEW_PAGE)
    sec.page_width = Cm(21.0)
    sec.page_height = Cm(29.7)
    sec.top_margin = Cm(2.5)
    sec.bottom_margin = Cm(2.5)
    sec.left_margin = Cm(3.2)
    sec.right_margin = Cm(2.0)
    clear_page_borders(sec)
    set_page_number_format(sec, fmt="lowerRoman", start=1)
    configure_header_footer(sec, is_roman=True)

    def _fm_title(text: str, before: float = 0):
        p = doc.add_paragraph()
        p.alignment = WD_ALIGN_PARAGRAPH.CENTER
        p.paragraph_format.space_before = Pt(before)
        p.paragraph_format.space_after = Pt(8)
        p.paragraph_format.keep_with_next = True
        r = p.add_run(text)
        force_run_arial(r, 13.5, bold=True)
        set_para_bottom_border(p, sz="6", space="4")
        return p

    # Abstract
    _fm_title("TÓM TẮT BÁO CÁO", before=0)
    abs_p1 = doc.add_paragraph()
    abs_p1.alignment = WD_ALIGN_PARAGRAPH.JUSTIFY
    abs_p1.paragraph_format.line_spacing = 1.35
    abs_p1.paragraph_format.space_after = Pt(6)
    add_inline_formatted(
        abs_p1,
        "Báo cáo này trình bày kết quả hoàn thiện kỹ thuật và thực nghiệm định lượng tại **Mốc M4 (Tuần 11)** của đề tài "
        "*“Xây dựng mạng node thu thập dữ liệu môi trường trên nền tảng nhúng Linux i.MX6 (MYIR) truyền về nền tảng IoT”*. "
        "Trên cơ sở danh sách tồn đọng từ Mốc M3, nhóm đã tái cấu trúc luồng nhận MQTT với `poll()` và keepalive `PINGREQ`, "
        "bổ sung phân giải DNS UDP có bộ nhớ đệm, chuẩn hóa đồng bộ thời gian thực SNTP, triển khai luồng Store-and-Forward "
        "theo lô MQTT QoS 1 gắn dấu thời gian gốc `ts`, thiết lập dịch vụ tự khởi chạy qua SysVinit, nâng cấp firmware ESP32 "
        "lên QoS 1 hỗ trợ đổi chu kỳ động qua MQTT/NVS, đồng thời tích hợp bộ tự ghi log CSV định kỳ trên board.",
        base_size=11.5,
    )
    abs_p2 = doc.add_paragraph()
    abs_p2.alignment = WD_ALIGN_PARAGRAPH.JUSTIFY
    abs_p2.paragraph_format.line_spacing = 1.35
    abs_p2.paragraph_format.space_after = Pt(12)
    add_inline_formatted(
        abs_p2,
        "Các đợt đo thực tế trên **2 mạch ESP32 thật** và **Gateway MYIR MYS-6ULX-IND** cho thấy hệ thống đáp ứng đầy đủ "
        "các yêu cầu định lượng: đổi chu kỳ linh hoạt `5s → 10s → 5s` không cần nạp lại code; vượt qua thử nghiệm ngắt kết nối "
        "Cloud **30 phút** (`736` bản tin đệm) với tỉ lệ phục hồi **100%** (`1.677/1.677` bản tin, điền đầy biểu đồ theo đúng `ts`); "
        "và vận hành độc lập qua router suốt **8 giờ 31 phút liên tục** ngày 14/12/2026 (`11.968` bản tin, `0` lần crash/reconnect, "
        "tỉ lệ Gateway→ThingsBoard **99,99%–100%**, End-to-End **99,44%**, độ trễ trung bình **3,72 giây**).",
        base_size=11.5,
    )

    # MỤC LỤC (clickable bookmarks -> headings)
    _fm_title("MỤC LỤC", before=8)
    for idx, (label, level, pg) in enumerate(toc_entries):
        p = doc.add_paragraph()
        p.paragraph_format.space_before = Pt(2 if level == 1 else 1)
        p.paragraph_format.space_after = Pt(2)
        p.paragraph_format.line_spacing = 1.2
        if level == 2:
            p.paragraph_format.left_indent = Cm(0.7)
        p.paragraph_format.tab_stops.add_tab_stop(Cm(15.8), WD_TAB_ALIGNMENT.RIGHT, WD_TAB_LEADER.DOTS)
        add_internal_hyperlink_line(
            p,
            label,
            pg,
            anchor=f"sec_{idx:02d}",
            size_pt=11.0 if level == 1 else 10.5,
            bold=(level == 1),
        )

    doc.add_page_break()

    # DANH MỤC BẢNG BIỂU (clickable bookmarks -> tables)
    _fm_title("DANH MỤC BẢNG BIỂU", before=0)
    for idx, (label, pg) in enumerate(table_entries, start=1):
        p = doc.add_paragraph()
        p.paragraph_format.space_before = Pt(1)
        p.paragraph_format.space_after = Pt(3)
        p.paragraph_format.line_spacing = 1.2
        p.paragraph_format.tab_stops.add_tab_stop(Cm(15.8), WD_TAB_ALIGNMENT.RIGHT, WD_TAB_LEADER.DOTS)
        add_internal_hyperlink_line(
            p,
            label,
            pg,
            anchor=f"tbl_{idx:02d}",
            size_pt=10.5,
            bold=False,
        )

    # DANH MỤC HÌNH ẢNH (clickable bookmarks -> figures)
    _fm_title("DANH MỤC HÌNH ẢNH", before=12)
    for idx, (label, pg) in enumerate(figure_entries, start=1):
        p = doc.add_paragraph()
        p.paragraph_format.space_before = Pt(1)
        p.paragraph_format.space_after = Pt(2)
        p.paragraph_format.line_spacing = 1.18
        p.paragraph_format.tab_stops.add_tab_stop(Cm(15.8), WD_TAB_ALIGNMENT.RIGHT, WD_TAB_LEADER.DOTS)
        add_internal_hyperlink_line(
            p,
            label,
            pg,
            anchor=f"fig_{idx:02d}",
            size_pt=9.8,
            bold=False,
        )

    # DANH MỤC THUẬT NGỮ VÀ TỪ VIẾT TẮT
    _fm_title("DANH MỤC TỪ VIẾT TẮT", before=14)
    abbr_rows = [
        ("Từ viết tắt", "Thuật ngữ đầy đủ", "Giải thích ngắn gọn trong phạm vi đề tài"),
        ("BSP", "Board Support Package", "Gói hỗ trợ phần cứng Linux nhúng do hãng MYIR cung cấp"),
        ("CSV", "Comma-Separated Values", "Định dạng tệp văn bản lưu bảng log định kỳ trên Gateway"),
        ("DNS", "Domain Name System", "Hệ thống phân giải tên miền thành địa chỉ IPv4 (port 53/UDP)"),
        ("E2E", "End-to-End", "Chuỗi truyền dẫn từ Node ESP32 qua EMQX và Gateway tới ThingsBoard"),
        ("MQTT", "Message Queuing Telemetry Transport", "Giao thức nhắn tin Pub/Sub chạy trên TCP dùng cho IoT"),
        ("NVS", "Non-Volatile Storage", "Bộ nhớ flash lưu cấu hình bền vững trên vi điều khiển ESP32"),
        ("QoS", "Quality of Service", "Mức đảm bảo chuyển phát gói tin MQTT (QoS 1: ít nhất 1 lần qua PUBACK)"),
        ("SNF", "Store-and-Forward", "Cơ chế lưu đệm cục bộ khi mất mạng và đẩy bù khi có kết nối lại"),
        ("SNTP", "Simple Network Time Protocol", "Giao thức đồng bộ thời gian thực chuẩn UTC qua UDP port 123"),
    ]
    tbl = doc.add_table(rows=len(abbr_rows), cols=3)
    tbl.alignment = WD_TABLE_ALIGNMENT.CENTER
    set_table_borders_bw(tbl)
    widths = [Cm(2.4), Cm(6.0), Cm(7.4)]
    for r_idx, row_data in enumerate(abbr_rows):
        row = tbl.rows[r_idx]
        set_row_cant_split(row)
        if r_idx == 0:
            set_row_header(row)
        for c_idx, val in enumerate(row_data):
            cell = row.cells[c_idx]
            cell.width = widths[c_idx]
            set_cell_margins(cell, top=60, bottom=60, left=85, right=85)
            cell.vertical_alignment = WD_ALIGN_VERTICAL.CENTER
            if r_idx == 0:
                set_cell_shading(cell, HEADER_SHADE)
            cp = cell.paragraphs[0]
            cp.alignment = WD_ALIGN_PARAGRAPH.CENTER if (r_idx == 0 or c_idx == 0) else WD_ALIGN_PARAGRAPH.LEFT
            cp.paragraph_format.space_before = Pt(0)
            cp.paragraph_format.space_after = Pt(0)
            cp.paragraph_format.line_spacing = 1.15
            run = cp.add_run(val)
            force_run_arial(run, 10.0, bold=(r_idx == 0 or c_idx == 0))


def compute_table_col_widths(ncols: int, table_idx: int) -> List[Cm]:
    total = 15.8
    if table_idx == 1 and ncols == 4:
        return [Cm(3.6), Cm(2.0), Cm(4.4), Cm(5.8)]
    if table_idx == 2 and ncols == 4:
        return [Cm(1.0), Cm(3.9), Cm(7.7), Cm(3.2)]
    if table_idx == 3 and ncols == 8:
        return [Cm(2.5), Cm(2.3), Cm(1.5), Cm(1.3), Cm(1.4), Cm(1.6), Cm(1.5), Cm(3.7)]
    if table_idx == 4 and ncols == 3:
        return [Cm(4.8), Cm(4.6), Cm(6.4)]
    if table_idx == 5 and ncols == 4:
        return [Cm(4.5), Cm(3.0), Cm(5.5), Cm(2.8)]
    if table_idx == 6 and ncols == 11:
        return [Cm(1.45), Cm(1.90), Cm(1.30), Cm(1.15), Cm(1.15), Cm(1.15), Cm(1.15), Cm(1.15), Cm(1.75), Cm(1.65), Cm(2.00)]
    if table_idx == 7 and ncols == 4:
        return [Cm(1.0), Cm(4.2), Cm(7.6), Cm(3.0)]
    return [Cm(total / ncols) for _ in range(ncols)]


def build_body_section(
    doc: Document,
    blocks: List[DocBlock],
    total_body_pages: int = 1,
) -> Tuple[List[Tuple[str, int]], List[str], List[str]]:
    sec = doc.add_section(WD_SECTION.NEW_PAGE)
    sec.page_width = Cm(21.0)
    sec.page_height = Cm(29.7)
    sec.top_margin = Cm(2.5)
    sec.bottom_margin = Cm(2.5)
    sec.left_margin = Cm(3.2)
    sec.right_margin = Cm(2.0)
    clear_page_borders(sec)
    set_page_number_format(sec, fmt="decimal", start=1)
    configure_header_footer(sec, is_roman=False, total_body_pages=total_body_pages)

    toc_titles: List[Tuple[str, int]] = []
    table_titles_out: List[str] = []
    figure_titles_out: List[str] = []

    tbl_counter = 0
    fig_counter = 0
    bm_id = 10

    for blk in blocks:
        if blk.kind == "h2" and blk.text.startswith("THÀNH VIÊN"):
            # Render before Mục 1 as introductory section
            p = doc.add_paragraph()
            p.paragraph_format.space_before = Pt(4)
            p.paragraph_format.space_after = Pt(6)
            p.paragraph_format.keep_with_next = True
            r = p.add_run("THÔNG TIN THỰC HIỆN VÀ PHÂN CÔNG MỐC M4")
            force_run_arial(r, 13.5, bold=True)
            set_para_bottom_border(p, sz="6", space="4")
            add_bookmark(p, bm_id, f"sec_{len(toc_titles):02d}")
            bm_id += 1
            toc_titles.append(("Thông tin thực hiện và phân công Mốc M4", 1))
            continue

        if blk.kind == "h1":
            clean_t = clean_md_heading(blk.text)
            p = doc.add_paragraph()
            p.paragraph_format.space_before = Pt(14)
            p.paragraph_format.space_after = Pt(6)
            p.paragraph_format.keep_with_next = True
            r = p.add_run(clean_t)
            force_run_arial(r, 13.5, bold=True)
            set_para_bottom_border(p, sz="6", space="4")
            add_bookmark(p, bm_id, f"sec_{len(toc_titles):02d}")
            bm_id += 1
            toc_titles.append((clean_t, 1))
            continue

        if blk.kind == "h2":
            clean_t = clean_md_heading(blk.text)
            p = doc.add_paragraph()
            p.paragraph_format.space_before = Pt(10)
            p.paragraph_format.space_after = Pt(4)
            p.paragraph_format.keep_with_next = True
            r = p.add_run(clean_t)
            force_run_arial(r, 12.0, bold=True)
            add_bookmark(p, bm_id, f"sec_{len(toc_titles):02d}")
            bm_id += 1
            toc_titles.append((clean_t, 2))
            continue

        if blk.kind == "quote":
            p = doc.add_paragraph()
            p.alignment = WD_ALIGN_PARAGRAPH.JUSTIFY
            p.paragraph_format.left_indent = Cm(0.3)
            p.paragraph_format.right_indent = Cm(0.3)
            p.paragraph_format.space_before = Pt(6)
            p.paragraph_format.space_after = Pt(8)
            p.paragraph_format.line_spacing = 1.25
            p.paragraph_format.keep_together = True
            set_callout_style(p)
            add_inline_formatted(p, blk.text, base_size=10.5)
            continue

        if blk.kind == "para":
            p = doc.add_paragraph()
            p.alignment = WD_ALIGN_PARAGRAPH.JUSTIFY
            p.paragraph_format.space_before = Pt(2)
            p.paragraph_format.space_after = Pt(5)
            p.paragraph_format.line_spacing = 1.35
            add_inline_formatted(p, blk.text, base_size=11.5)
            continue

        if blk.kind == "bullet":
            p = doc.add_paragraph()
            p.alignment = (
                WD_ALIGN_PARAGRAPH.LEFT
                if "https://" in blk.text or "http://" in blk.text
                else WD_ALIGN_PARAGRAPH.JUSTIFY
            )
            p.paragraph_format.left_indent = Cm(0.6 + blk.indent_level * 0.5)
            p.paragraph_format.first_line_indent = Cm(-0.35)
            p.paragraph_format.space_before = Pt(1)
            p.paragraph_format.space_after = Pt(4)
            p.paragraph_format.line_spacing = 1.3
            prefix = "•  " if blk.indent_level == 0 else "–  "
            r_pre = p.add_run(prefix)
            force_run_arial(r_pre, 11.5, bold=True)
            add_inline_formatted(p, blk.text, base_size=11.5)
            continue

        if blk.kind == "num_item":
            p = doc.add_paragraph()
            p.alignment = WD_ALIGN_PARAGRAPH.JUSTIFY
            p.paragraph_format.left_indent = Cm(0.6)
            p.paragraph_format.first_line_indent = Cm(-0.45)
            p.paragraph_format.space_before = Pt(1)
            p.paragraph_format.space_after = Pt(4)
            p.paragraph_format.line_spacing = 1.3
            add_inline_formatted(p, blk.text, base_size=11.5)
            continue

        if blk.kind == "table":
            tbl_counter += 1
            t_title = (
                TABLE_TITLES[tbl_counter - 1]
                if tbl_counter <= len(TABLE_TITLES)
                else f"Bảng dữ liệu số {tbl_counter}"
            )
            full_caption = f"Bảng {tbl_counter}: {t_title}"
            table_titles_out.append(full_caption)

            cap_p = doc.add_paragraph()
            cap_p.alignment = WD_ALIGN_PARAGRAPH.CENTER
            cap_p.paragraph_format.space_before = Pt(8)
            cap_p.paragraph_format.space_after = Pt(4)
            cap_p.paragraph_format.keep_with_next = True
            r_b = cap_p.add_run(f"Bảng {tbl_counter}: ")
            force_run_arial(r_b, 10.5, bold=True)
            r_t = cap_p.add_run(t_title)
            force_run_arial(r_t, 10.5, italic=True)
            add_bookmark(cap_p, bm_id, f"tbl_{tbl_counter:02d}")
            bm_id += 1

            nrows = len(blk.rows)
            ncols = len(blk.rows[0])
            widths = compute_table_col_widths(ncols, tbl_counter)
            font_sz = 8.5 if ncols >= 8 else 10.0

            tbl = doc.add_table(rows=nrows, cols=ncols)
            tbl.autofit = False
            tbl.alignment = WD_TABLE_ALIGNMENT.CENTER
            for ci, w_cm in enumerate(widths):
                tbl.columns[ci].width = w_cm
            set_table_borders_bw(tbl)

            for r_idx, row_vals in enumerate(blk.rows):
                row = tbl.rows[r_idx]
                set_row_cant_split(row)
                if r_idx == 0:
                    set_row_header(row)
                for c_idx, cell_txt in enumerate(row_vals):
                    cell = row.cells[c_idx]
                    cell.width = widths[c_idx]
                    set_cell_margins(
                        cell,
                        top=50 if ncols >= 8 else 70,
                        bottom=50 if ncols >= 8 else 70,
                        left=38 if ncols >= 8 else 85,
                        right=38 if ncols >= 8 else 85,
                    )
                    cell.vertical_alignment = WD_ALIGN_VERTICAL.CENTER
                    if r_idx == 0:
                        set_cell_shading(cell, HEADER_SHADE)
                    cp = cell.paragraphs[0]
                    al = blk.alignments[c_idx] if c_idx < len(blk.alignments) else "left"
                    if r_idx == 0 or al == "center":
                        cp.alignment = WD_ALIGN_PARAGRAPH.CENTER
                    elif al == "right":
                        cp.alignment = WD_ALIGN_PARAGRAPH.RIGHT
                    else:
                        cp.alignment = WD_ALIGN_PARAGRAPH.LEFT
                    cp.paragraph_format.space_before = Pt(0)
                    cp.paragraph_format.space_after = Pt(0)
                    cp.paragraph_format.line_spacing = 1.15
                    add_inline_formatted(
                        cp,
                        cell_txt,
                        base_size=font_sz,
                        base_bold=(r_idx == 0),
                    )

            sp_p = doc.add_paragraph()
            sp_p.paragraph_format.space_before = Pt(0)
            sp_p.paragraph_format.space_after = Pt(4)
            continue

        if blk.kind == "image" and blk.img_path and blk.img_path.exists():
            fig_counter += 1
            fig_caption = f"Hình {fig_counter}: {blk.text}"
            figure_titles_out.append(fig_caption)

            with Image.open(blk.img_path) as im:
                px_w, px_h = im.size
            aspect = px_h / px_w
            # Max width 15.0 cm, max height 11.2 cm so image + caption stay together cleanly
            max_w_cm = 15.0
            max_h_cm = 11.2
            width_cm = max_w_cm
            height_cm = width_cm * aspect
            if height_cm > max_h_cm:
                height_cm = max_h_cm
                width_cm = height_cm / aspect

            img_p = doc.add_paragraph()
            img_p.alignment = WD_ALIGN_PARAGRAPH.CENTER
            img_p.paragraph_format.space_before = Pt(6)
            img_p.paragraph_format.space_after = Pt(3)
            img_p.paragraph_format.keep_with_next = True
            run = img_p.add_run()
            run.add_picture(str(blk.img_path), width=Cm(width_cm))
            add_bookmark(img_p, bm_id, f"fig_{fig_counter:02d}")
            bm_id += 1

            cap_p = doc.add_paragraph()
            cap_p.alignment = WD_ALIGN_PARAGRAPH.CENTER
            cap_p.paragraph_format.space_before = Pt(0)
            cap_p.paragraph_format.space_after = Pt(8)
            r_f = cap_p.add_run(f"Hình {fig_counter}: ")
            force_run_arial(r_f, 10.5, bold=True)
            r_c = cap_p.add_run(blk.text)
            force_run_arial(r_c, 10.5, italic=True)
            continue

    # Formal closing section
    end_h = doc.add_paragraph()
    end_h.paragraph_format.space_before = Pt(14)
    end_h.paragraph_format.space_after = Pt(6)
    end_h.paragraph_format.keep_with_next = True
    r_eh = end_h.add_run("TÀI LIỆU THAM KHẢO VÀ HIỆN VẬT KIỂM CHỨNG")
    force_run_arial(r_eh, 13.5, bold=True)
    set_para_bottom_border(end_h, sz="6", space="4")
    add_bookmark(end_h, bm_id, f"sec_{len(toc_titles):02d}")
    bm_id += 1
    toc_titles.append(("Tài liệu tham khảo và hiện vật kiểm chứng", 1))

    refs = [
        "[1] Nhóm N06 – Đồ án 1 (CE201), Bản đặc tả đề tài và kế hoạch thực hiện Đồ án 1 (BaoCao/N06.pdf), Trường ĐH Công nghệ Thông tin – ĐHQG-HCM, 2026.",
        "[2] Nhóm N06 – Đồ án 1 (CE201), Báo cáo tiến độ Mốc M3 – Tích hợp toàn hệ thống End-to-End (BaoCao/Bao_cao_M3_N06.docx), 29/11/2026.",
        "[3] Kho mã nguồn Gateway Linux i.MX6 (MYIR MYS-6ULX-IND – Mai Thế Hùng): https://github.com/Hung546/Iot-Linux-Gateway.git (bao gồm gateway_c/gateway_server.c, gateway_c/gateway_service.sh, gateway_c/gateway_config.json).",
        "[4] Kịch bản và nhật ký thực nghiệm tự động Mốc M4: scripts/m4_monitor.py, logs/m4_outage_30m.csv (148 mẫu ngắt mạng 30 phút), logs/m4_14dec_board.csv (512 mẫu vận hành dài hạn).",
        "[5] Kho mã nguồn Firmware Node ESP32 (Phan Xuân Hoàng): https://github.com/PhanHoang2911/-Iot-ESP32-Sensor-Node.git (nhánh chính & PR fix/m4-stability-and-config hỗ trợ MQTT QoS 1 và đổi chu kỳ động).",
    ]
    for ref in refs:
        rp = doc.add_paragraph()
        rp.alignment = WD_ALIGN_PARAGRAPH.LEFT
        rp.paragraph_format.left_indent = Cm(0.7)
        rp.paragraph_format.first_line_indent = Cm(-0.7)
        rp.paragraph_format.space_before = Pt(1)
        rp.paragraph_format.space_after = Pt(4)
        rp.paragraph_format.line_spacing = 1.25
        add_text_with_urls(rp, ref, size_pt=10.5)

    return toc_titles, table_titles_out, figure_titles_out


def generate_docx(
    blocks: List[DocBlock],
    toc_entries: List[Tuple[str, int, str]],
    table_entries: List[Tuple[str, str]],
    figure_entries: List[Tuple[str, str]],
    output_path: Path,
    total_body_pages: int = 1,
    include_cover: bool = False,
):
    doc = Document()
    # Force all defined styles in styles.xml to Arial #000000
    for st in doc.styles:
        if hasattr(st, "font"):
            force_style_arial(st, 11.5)
    normal = doc.styles["Normal"]
    force_style_arial(normal, 11.5)
    normal.paragraph_format.line_spacing = 1.35

    if include_cover:
        add_cover_page(doc)
    add_front_matter(
        doc, toc_entries, table_entries, figure_entries, first_section=(not include_cover)
    )
    toc_titles, tbl_titles, fig_titles = build_body_section(
        doc, blocks, total_body_pages=total_body_pages
    )

    output_path.parent.mkdir(parents=True, exist_ok=True)
    doc.save(str(output_path))
    return toc_titles, tbl_titles, fig_titles


def extract_pdf_page_numbers(
    pdf_path: Path,
    toc_titles: List[Tuple[str, int]],
    tbl_titles: List[str],
    fig_titles: List[str],
) -> Tuple[List[Tuple[str, int, str]], List[Tuple[str, str]], List[Tuple[str, str]], int]:
    txt = subprocess.check_output(["pdftotext", str(pdf_path), "-"], text=True)
    pages = txt.split("\x0c")
    while pages and not pages[-1].strip():
        pages.pop()
    body_start_idx = 0
    for idx, pg in enumerate(pages):
        if "THÔNG TIN THỰC HIỆN VÀ PHÂN CÔNG MỐC M4" in pg and "MỤC LỤC" not in pg:
            body_start_idx = idx
            break
    total_body_pages = max(1, len(pages) - body_start_idx)

    def find_body_page(needle: str) -> str:
        norm_needle = re.sub(r"\s+", " ", needle).strip().lower()
        prefix = norm_needle[:42]
        for idx in range(body_start_idx, len(pages)):
            norm_pg = re.sub(r"\s+", " ", pages[idx]).lower()
            if norm_needle in norm_pg or prefix in norm_pg:
                return str(idx - body_start_idx + 1)
        return "?"

    toc_out = [(title, lvl, find_body_page(title)) for title, lvl in toc_titles]
    tbl_out = [(t, find_body_page(t.split(":")[0] + ":")) for t in tbl_titles]
    fig_out = [(f, find_body_page(f.split(":")[0] + ":")) for f in fig_titles]
    return toc_out, tbl_out, fig_out, total_body_pages


def main():
    md_text = MD_PATH.read_text(encoding="utf-8")
    blocks = parse_markdown_body(md_text)

    with tempfile.TemporaryDirectory() as tmpdir:
        tmp_docx = Path(tmpdir) / "pass1.docx"
        dummy_toc = [("Đang cập nhật...", 1, "1")]
        dummy_tbl = [("Bảng 1", "1")]
        dummy_fig = [("Hình 1", "1")]
        toc_titles, tbl_titles, fig_titles = generate_docx(
            blocks, dummy_toc, dummy_tbl, dummy_fig, tmp_docx, total_body_pages=1
        )
        subprocess.run(
            ["libreoffice", "--headless", "--convert-to", "pdf", "--outdir", tmpdir, str(tmp_docx)],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        pass1_pdf = Path(tmpdir) / "pass1.pdf"
        toc_entries, table_entries, figure_entries, total_body_pages = extract_pdf_page_numbers(
            pass1_pdf, toc_titles, tbl_titles, fig_titles
        )

    # Pass 2: build final DOCX with exact page numbers
    generate_docx(
        blocks,
        toc_entries,
        table_entries,
        figure_entries,
        OUT_DOCX,
        total_body_pages=total_body_pages,
    )
    print(f"Generated {OUT_DOCX} (body pages: {total_body_pages})")
    print("TOC entries:", len(toc_entries), "Tables:", len(table_entries), "Figures:", len(figure_entries))
    for t, lvl, pg in toc_entries:
        print(f"  [L{lvl}] p.{pg}: {t}")


if __name__ == "__main__":
    main()
