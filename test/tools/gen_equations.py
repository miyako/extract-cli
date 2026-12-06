"""Write test/corpus/equations.docx: Office Math (OMML) in a paragraph, on
its own line, in a list item and in a table cell.

usage: python3 test/tools/gen_equations.py test/corpus   (needs python-docx)
"""
import sys

from docx import Document
from docx.oxml import parse_xml

out = sys.argv[1] if len(sys.argv) > 1 else "."
M = 'xmlns:m="http://schemas.openxmlformats.org/officeDocument/2006/math"'


def r(t):
    return '<m:r><m:t xml:space="preserve">%s</m:t></m:r>' % t


def math(body):
    return parse_xml('<m:oMath %s>%s</m:oMath>' % (M, body))


def para_math(body):
    return parse_xml('<m:oMathPara %s><m:oMath>%s</m:oMath></m:oMathPara>' % (M, body))


AREA = r("A=π") + '<m:sSup><m:e>%s</m:e><m:sup>%s</m:sup></m:sSup>' % (r("r"), r("2"))
FRAC = '<m:f><m:num>%s</m:num><m:den>%s</m:den></m:f>' % (r("a+b"), r("2"))
SUM = ('<m:nary><m:naryPr><m:chr m:val="∑"/></m:naryPr><m:sub>%s</m:sub><m:sup>%s</m:sup><m:e>%s</m:e></m:nary>'
       % (r("k=1"), r("n"), '<m:sSub><m:e>%s</m:e><m:sub>%s</m:sub></m:sSub>' % (r("x"), r("k"))))
ROOT = '<m:rad><m:radPr><m:degHide m:val="1"/></m:radPr><m:deg/><m:e>%s</m:e></m:rad>' % r("x+1")
DELIM = '<m:d><m:dPr><m:begChr m:val="["/><m:endChr m:val="]"/></m:dPr><m:e>%s</m:e><m:e>%s</m:e></m:d>' % (r("a"), r("b"))
FUNC = '<m:func><m:fName>%s</m:fName><m:e>%s</m:e></m:func>' % (r("sin"), r("θ"))
LIM = '<m:limLow><m:e>%s</m:e><m:lim>%s</m:lim></m:limLow>' % (r("lim"), r("n→∞"))
ESC = r("50% of $5 &amp; #1_a")

d = Document()
d.add_heading("Equations", 1)
p = d.add_paragraph("The area of a circle is ")
p._p.append(math(AREA))
p.add_run(", and the mean is ")
p._p.append(math(FRAC))
p.add_run(".")
d.add_paragraph()._p.append(para_math(SUM))
p = d.add_paragraph()
p._p.append(math(ROOT))
p._p.append(math(DELIM))
d.add_paragraph()._p.append(para_math(FUNC + r("+") + LIM))
d.add_paragraph()._p.append(para_math(ESC))
p = d.add_paragraph("Square it: ", style="List Bullet")
p._p.append(math(AREA))
d.add_paragraph("Plain item", style="List Bullet")
t = d.add_table(rows=1, cols=2)
t.cell(0, 0).paragraphs[0].add_run("Mean ")
t.cell(0, 0).paragraphs[0]._p.append(math(FRAC))
t.cell(0, 1).text = "no math"
d.add_paragraph("The end.")
d.save(out + "/equations.docx")
