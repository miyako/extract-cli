"""Write test/corpus/formatting.docx: run formatting and hyperlinks.

usage: python3 test/tools/gen_formatting.py test/corpus   (needs python-docx)
"""
import sys

from docx import Document
from docx.enum.style import WD_STYLE_TYPE
from docx.oxml import OxmlElement
from docx.oxml.ns import qn
from docx.opc.constants import RELATIONSHIP_TYPE as RT

out = sys.argv[1]
d = Document()


def link(par, text, url=None, anchor=None, italic=False):
    h = OxmlElement("w:hyperlink")
    if url:
        h.set(qn("r:id"), par.part.relate_to(url, RT.HYPERLINK, is_external=True))
    if anchor:
        h.set(qn("w:anchor"), anchor)
    r = OxmlElement("w:r")
    if italic:
        rpr = OxmlElement("w:rPr")
        rpr.append(OxmlElement("w:i"))
        r.append(rpr)
    t = OxmlElement("w:t")
    t.text = text
    r.append(t)
    h.append(r)
    par._p.append(h)


d.add_heading("Formatting", 0)
p = d.add_paragraph("Normal ")
p.add_run("bold").bold = True
p.add_run(" ")
p.add_run("italic").italic = True
p.add_run(" ")
p.add_run("under").underline = True
p.add_run(" ")
p.add_run("struck").font.strike = True
p.add_run(" H")
p.add_run("2").font.subscript = True
p.add_run("O and x")
p.add_run("2").font.superscript = True
p.add_run(".")

p = d.add_paragraph()
p.add_run("Whole paragraph bold").bold = True

p = d.add_paragraph()
p.add_run("two").bold = True
p.add_run(" ")
p.add_run("words").bold = True
p.add_run(" then plain")

p = d.add_paragraph("See ")
link(p, "the site", url="https://Example.com:443/a/./b/../c?q=1")
p.add_run(" and ")
link(p, "italic link", url="https://example.com/x", anchor="part", italic=True)
p.add_run(" but not ")
link(p, "an anchor", anchor="_Toc1")
p.add_run(".")

h = d.add_heading("Heading with ", 1)
h.add_run("italic").italic = True

st = d.styles.add_style("Strong Para", WD_STYLE_TYPE.PARAGRAPH)
st.base_style = d.styles["Normal"]
st.font.bold = True
d.add_paragraph("A paragraph in a bold style", style="Strong Para")

p = d.add_paragraph("Paragraph mark bold")
ppr = p._p.get_or_add_pPr()
rpr = OxmlElement("w:rPr")
rpr.append(OxmlElement("w:b"))
ppr.append(rpr)

p = d.add_paragraph("Item with ", style="List Bullet")
p.add_run("bold").bold = True
p.add_run(" text")
p = d.add_paragraph(style="List Bullet")
p.add_run("Whole item italic").italic = True

# tables: plain cells, rich cells (formatting, paragraphs, a list, a nested
# table) and a single-cell table, which docling unwraps
t = d.add_table(rows=3, cols=2)
t.cell(0, 0).text = "Name"
t.cell(0, 1).text = "Notes"
t.cell(1, 0).text = "plain"
c = t.cell(1, 1)
c.paragraphs[0].add_run("bold").bold = True
c.paragraphs[0].add_run(" and plain")
t.cell(2, 0).text = "First paragraph"
t.cell(2, 0).add_paragraph("Second paragraph")
c = t.cell(2, 1)
c.paragraphs[0].text = "Items:"
c.add_paragraph("one", style="List Bullet")
c.add_paragraph("two", style="List Bullet")
inner = c.add_table(rows=1, cols=2)
inner.cell(0, 0).text = "n1"
inner.cell(0, 1).text = "n2"
one = d.add_table(rows=1, cols=1)
one.cell(0, 0).text = "Unwrapped single cell"
d.add_paragraph("After the tables")

d.save(out + "/formatting.docx")
