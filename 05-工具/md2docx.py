#!/usr/bin/env python3
"""把 Markdown 转成 Word（.docx），面向中文技术文档。

支持：# 标题、表格、``` 代码块、- 列表、1. 有序列表、> 引用、--- 分隔线、
      **粗体**、`行内代码`、- [ ] 复选框

用法：python md2docx.py 输入.md 输出.docx ["文档标题"]
"""
import re
import sys

from docx import Document
from docx.enum.table import WD_TABLE_ALIGNMENT
from docx.enum.text import WD_ALIGN_PARAGRAPH
from docx.oxml import OxmlElement
from docx.oxml.ns import qn
from docx.shared import Pt, RGBColor, Cm

CN_FONT = "微软雅黑"
CODE_FONT = "Consolas"
BODY_PT = 10.5


def set_run_font(run, name=CN_FONT, size=BODY_PT, bold=None, color=None, italic=None):
    run.font.name = name
    run.font.size = Pt(size)
    rpr = run._element.get_or_add_rPr()
    rfonts = rpr.find(qn("w:rFonts"))
    if rfonts is None:
        rfonts = OxmlElement("w:rFonts")
        rpr.append(rfonts)
    rfonts.set(qn("w:eastAsia"), name)
    rfonts.set(qn("w:ascii"), name)
    rfonts.set(qn("w:hAnsi"), name)
    if bold is not None:
        run.font.bold = bold
    if italic is not None:
        run.font.italic = italic
    if color is not None:
        run.font.color.rgb = RGBColor(*color)


def shade(paragraph, hex_fill="F2F2F2"):
    p_pr = paragraph._p.get_or_add_pPr()
    shd = OxmlElement("w:shd")
    shd.set(qn("w:val"), "clear")
    shd.set(qn("w:color"), "auto")
    shd.set(qn("w:fill"), hex_fill)
    p_pr.append(shd)


def left_border(paragraph, color="BFBFBF"):
    p_pr = paragraph._p.get_or_add_pPr()
    borders = OxmlElement("w:pBdr")
    left = OxmlElement("w:left")
    left.set(qn("w:val"), "single")
    left.set(qn("w:sz"), "12")
    left.set(qn("w:space"), "6")
    left.set(qn("w:color"), color)
    borders.append(left)
    p_pr.append(borders)


def bottom_border(paragraph, color="D9D9D9"):
    p_pr = paragraph._p.get_or_add_pPr()
    borders = OxmlElement("w:pBdr")
    bottom = OxmlElement("w:bottom")
    bottom.set(qn("w:val"), "single")
    bottom.set(qn("w:sz"), "6")
    bottom.set(qn("w:space"), "1")
    bottom.set(qn("w:color"), color)
    borders.append(bottom)
    p_pr.append(borders)


def plain(text):
    """去掉标题里的 ` 和 * 标记"""
    return text.replace("`", "").replace("**", "").strip()


INLINE = re.compile(r"(\*\*.+?\*\*|`[^`]+?`|\*[^*\n]+?\*)")


def add_inline(paragraph, text, base_size=BODY_PT, base_bold=False):
    """处理 **粗体** / `代码` / *斜体*"""
    for token in INLINE.split(text):
        if not token:
            continue
        if token.startswith("**") and token.endswith("**") and len(token) > 4:
            set_run_font(paragraph.add_run(plain(token[2:-2])), size=base_size, bold=True)
        elif token.startswith("`") and token.endswith("`") and len(token) > 2:
            set_run_font(paragraph.add_run(token[1:-1]), name=CODE_FONT, size=base_size - 0.5)
        elif token.startswith("*") and token.endswith("*") and len(token) > 2:
            set_run_font(paragraph.add_run(token[1:-1]), size=base_size, italic=True)
        else:
            set_run_font(paragraph.add_run(token), size=base_size, bold=base_bold)


def split_row(line):
    line = line.strip()
    if line.startswith("|"):
        line = line[1:]
    if line.endswith("|"):
        line = line[:-1]
    return [c.strip() for c in line.split("|")]


def is_sep(line):
    return bool(re.fullmatch(r"\|?[\s:|-]+\|?", line.strip())) and "-" in line


def add_table(doc, rows):
    header, body = rows[0], rows[1:]
    table = doc.add_table(rows=1, cols=len(header))
    table.style = "Table Grid"
    table.alignment = WD_TABLE_ALIGNMENT.CENTER
    table.autofit = True

    for i, cell_text in enumerate(header):
        cell = table.rows[0].cells[i]
        cell.text = ""
        p = cell.paragraphs[0]
        set_run_font(p.add_run(cell_text), size=BODY_PT - 0.5, bold=True)
        p.alignment = WD_ALIGN_PARAGRAPH.LEFT

    for row in body:
        cells = table.add_row().cells
        for i, cell_text in enumerate(row[: len(header)]):
            cells[i].text = ""
            p = cells[i].paragraphs[0]
            add_inline(p, cell_text, base_size=BODY_PT - 0.5)

    doc.add_paragraph()


def convert(md_path, docx_path, title=None):
    lines = open(md_path, encoding="utf-8").read().splitlines()

    doc = Document()
    sec = doc.sections[0]
    sec.left_margin = Cm(2.2)
    sec.right_margin = Cm(2.2)
    sec.top_margin = Cm(2.0)
    sec.bottom_margin = Cm(2.0)

    style = doc.styles["Normal"]
    style.font.name = CN_FONT
    style.font.size = Pt(BODY_PT)
    style.element.rPr.rFonts.set(qn("w:eastAsia"), CN_FONT)

    if title:
        first_is_h1 = lines and re.match(r"^#\s+", lines[0].strip() or "")
        if not first_is_h1:
            hp = doc.add_heading(title, level=0)
            for r in hp.runs:
                set_run_font(r, size=22, bold=True, color=(0x1F, 0x3A, 0x5F))

    i = 0
    n = len(lines)
    while i < n:
        raw = lines[i]
        line = raw.rstrip()

        # 代码块
        if line.strip().startswith("```"):
            i += 1
            while i < n and not lines[i].strip().startswith("```"):
                code_line = lines[i].rstrip()
                p = doc.add_paragraph()
                p.paragraph_format.space_before = Pt(0)
                p.paragraph_format.space_after = Pt(0)
                p.paragraph_format.left_indent = Cm(0.4)
                shade(p, "F4F5F7")
                set_run_font(p.add_run(code_line if code_line else " "), name=CODE_FONT, size=9)
                i += 1
            i += 1
            continue

        # 表格
        if line.strip().startswith("|") and i + 1 < n and is_sep(lines[i + 1]):
            rows = [split_row(line)]
            i += 2
            while i < n and lines[i].strip().startswith("|"):
                rows.append(split_row(lines[i]))
                i += 1
            add_table(doc, rows)
            continue

        stripped = line.strip()

        # 分隔线
        if stripped in ("---", "***", "___"):
            p = doc.add_paragraph()
            p.paragraph_format.space_before = Pt(4)
            p.paragraph_format.space_after = Pt(6)
            bottom_border(p, "D9D9D9")
            i += 1
            continue

        # 标题
        m = re.match(r"^(#{1,4})\s+(.*)$", stripped)
        if m:
            level = len(m.group(1))
            text = plain(m.group(2))
            hp = doc.add_heading(level=min(level, 4))
            for r in hp.runs:
                r.text = ""
            set_run_font(hp.add_run(text), size={1: 17, 2: 14, 3: 12.5, 4: 11.5}[level],
                         bold=True, color=(0x1F, 0x3A, 0x5F))
            i += 1
            continue

        # 引用
        if stripped.startswith(">"):
            text = stripped.lstrip(">").strip()
            p = doc.add_paragraph()
            p.paragraph_format.left_indent = Cm(0.6)
            p.paragraph_format.space_before = Pt(2)
            p.paragraph_format.space_after = Pt(2)
            left_border(p, "C9D6E8")
            add_inline(p, text, base_size=BODY_PT - 0.5)
            for r in p.runs:
                r.font.color.rgb = RGBColor(0x44, 0x4A, 0x52)
            i += 1
            continue

        # 复选框
        m = re.match(r"^-\s+\[( |x)\]\s+(.*)$", stripped)
        if m:
            p = doc.add_paragraph()
            p.paragraph_format.left_indent = Cm(0.6)
            mark = "☑ " if m.group(1) == "x" else "☐ "
            set_run_font(p.add_run(mark), size=BODY_PT + 1)
            add_inline(p, m.group(2))
            i += 1
            continue

        # 无序列表
        m = re.match(r"^[-*]\s+(.*)$", stripped)
        if m:
            p = doc.add_paragraph(style="List Bullet")
            p.paragraph_format.left_indent = Cm(0.75)
            add_inline(p, m.group(1))
            i += 1
            continue

        # 有序列表（保留原编号，避免 Word 自动编号连号）
        m = re.match(r"^(\d+)[.)]\s+(.*)$", stripped)
        if m:
            p = doc.add_paragraph()
            p.paragraph_format.left_indent = Cm(0.75)
            p.paragraph_format.first_line_indent = Cm(-0.55)
            set_run_font(p.add_run(f"{m.group(1)}. "), bold=True)
            add_inline(p, m.group(2))
            i += 1
            continue

        # 空行
        if not stripped:
            i += 1
            continue

        # 普通段落
        p = doc.add_paragraph()
        p.paragraph_format.space_after = Pt(4)
        add_inline(p, stripped)
        i += 1

    doc.save(docx_path)
    return docx_path


if __name__ == "__main__":
    src, dst = sys.argv[1], sys.argv[2]
    ttl = sys.argv[3] if len(sys.argv) > 3 else None
    convert(src, dst, ttl)
    print("OK", dst)